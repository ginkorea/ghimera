"""Compare private metadata encodings in memory on a fenced synthetic installation."""

import argparse
import gzip
import hashlib
import json
import os
import tempfile
import time
from collections import Counter
from pathlib import Path

import orjson

try:
    import msgpack
except ImportError:
    from pip._vendor import msgpack

# Never transform original responses or public wire records.
NAMES = (
    "header.json",
    "summary.json",
    "checkpoint.json",
    "source-control.json",
    "research-control.json",
)
REFERENCE = "$test_config_sha256"


def encoded(record, compact):
    if compact:
        return orjson.dumps(record)
    return json.dumps(record, ensure_ascii=False, separators=(",", ":")).encode()


def replace(row, transform):
    if isinstance(row, dict):
        if set(row) == {REFERENCE}:
            return transform(row)
        return {
            k: transform(v)
            if k in ("config", "effective_config") and isinstance(v, dict)
            else replace(v, transform)
            for k, v in row.items()
        }
    if isinstance(row, list):
        return [replace(v, transform) for v in row]
    return row


def measure(root, output):
    totals = Counter()
    allocated = Counter()
    configs = {}

    def keep(mode, path, data):
        key = output / (mode + "-" + path)
        with key.open("xb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        allocated[mode] += key.stat().st_blocks * 512
        assert key.read_bytes() == data
        return len(data)

    def share(row):
        assert REFERENCE not in row
        raw = orjson.dumps(row)
        digest = hashlib.sha256(raw).hexdigest()
        if digest in configs:
            assert raw == gzip.decompress(configs[digest])
        else:
            configs[digest] = gzip.compress(raw, mtime=0, compresslevel=6)
        totals["references"] += 1
        return {REFERENCE: digest}

    def expand(row):
        raw = gzip.decompress(configs[row[REFERENCE]])
        assert hashlib.sha256(raw).hexdigest() == row[REFERENCE]
        return orjson.loads(raw)

    elapsed = Counter()
    for journal in (root / "runs").iterdir():
        assert (journal / "summary.json").is_file()
        for name in NAMES:
            file = journal / name
            if not file.exists():
                continue
            raw = file.read_bytes()
            compact = name == "checkpoint.json"
            start = time.process_time_ns()
            row = orjson.loads(raw) if compact else json.loads(raw)
            elapsed["json_decode"] += time.process_time_ns() - start
            assert encoded(row, compact) == raw
            start = time.process_time_ns()
            packed = msgpack.packb(row, use_bin_type=True)
            elapsed["pack"] += time.process_time_ns() - start
            start = time.process_time_ns()
            decoded = msgpack.unpackb(packed, raw=False)
            elapsed["unpack"] += time.process_time_ns() - start
            assert encoded(decoded, compact) == raw
            reduced = gzip.compress(orjson.dumps(replace(row, share)), compresslevel=6, mtime=0)
            expanded = replace(orjson.loads(gzip.decompress(reduced)), expand)
            assert encoded(expanded, compact) == raw
            number = str(totals["files"])
            totals.update(
                files=1,
                plain=keep("plain", number, raw),
                msgpack=keep("msgpack", number, packed),
                gzip_json=keep("gzip_json", number, gzip.compress(raw, compresslevel=6, mtime=0)),
                gzip_msgpack=keep(
                    "gzip_msgpack", number, gzip.compress(packed, compresslevel=6, mtime=0)
                ),
                gzip_shared=keep("gzip_shared", number, reduced),
            )
    totals["gzip_shared"] += sum(keep("gzip_shared", key, data) for key, data in configs.items())
    assert totals["files"] and totals["references"]
    print(json.dumps(dict(**totals, allocated=allocated, shared=len(configs), cpu_ns=elapsed)))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("installation", type=Path)
    if not __debug__:
        parser.error("enable assertions")
    with tempfile.TemporaryDirectory() as work:
        measure(parser.parse_args().installation, Path(work))
