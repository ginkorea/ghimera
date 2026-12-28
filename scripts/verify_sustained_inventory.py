"""Count distinct evidence during the normal final audit of a frozen sustained window."""

import argparse
import gzip
import hashlib
import json
import os
import time
from pathlib import Path


def sha(data):
    return hashlib.sha256(data).hexdigest()


def expected(edits):
    result = set()
    for host in ("one", "two", "three"):
        for page in ("plain", "held-" + host):
            text = f"<article><h1>{host} {page}</h1><p>Evidence.</p></article>"
            result.add((f"https://{host}.test/{page}", sha(text.encode())))
    for i in range(1, edits + 1):
        text = f"<article><h1>Observed edition {i}</h1><p>Evidence {i}.</p></article>"
        result.add(("https://one.test/plain", sha(text.encode())))
    return result


def read(root):
    versions = []
    for file in root.rglob("*.items.jsonl.gz"):
        for line in gzip.decompress(file.read_bytes()).splitlines():
            item = json.loads(line)
            versions.append((item["url"], item["watch"]["body_sha256"]))
    return versions


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument(
        "--constrained", action="store_true", help="read the complete frozen ARM64 scope trial"
    )
    args = parser.parse_args()
    if not __debug__:
        parser.error("run with assertions enabled")
    fixtures = Path(__file__).resolve().parents[1] / "native/tests/fixtures"
    limits = json.loads((fixtures / "portable.json").read_bytes())["baseline"]
    span = limits["seconds"]
    if args.constrained:
        span = json.loads((fixtures / "resilience-scope.json").read_bytes())["duration_seconds"]
    started = time.monotonic()
    header = None
    with (args.root / "log").open() as log:
        while time.monotonic() - started <= span + 100:
            at = log.tell()
            text = log.readline()
            if not text.endswith("\n"):
                log.seek(at)
                time.sleep(0.25)
                continue
            last = json.loads(text)
            if header is None:
                header = last
                assert header["event"] == "start" and header["seconds"] == span
                assert header["load"]["watch_seconds"] == 60 and header["with_faults"]
            if last["event"] == "sample" and last["elapsed"] >= span:
                break
        else:
            raise TimeoutError("no complete comparison interval")
    assert last["edits"] >= limits["min_edits"] * span // limits["seconds"]
    (installation,) = args.root.glob("ghn-*")
    # Directory handles stay bound if the audit relocates the stores.
    handles = []
    try:
        for name in ("out", "state/missions"):
            handles.append(os.open(installation / name, os.O_RDONLY | os.O_DIRECTORY))
        watch, missions = [read(Path(f"/proc/self/fd/{fd}")) for fd in handles]
    finally:
        for fd in handles:
            os.close(fd)

    def totals(rows):
        return dict(
            records=len(rows),
            versions=len(set(rows)),
            urls=len({u for u, _ in rows}),
            digests=len({v for _, v in rows}),
        )

    keys = set(watch + missions)
    proof = dict(
        edits=last["edits"],
        waves=last["waves"],
        watch=totals(watch),
        missions=totals(missions),
        total=totals(watch + missions),
        sha256=sha(json.dumps(sorted(keys)).encode()),
    )
    all_versions = expected(last["edits"])
    assert len(watch) == last["edits"] + 2 and len(missions) == last["waves"] * 12
    assert set(watch) == {key for key in all_versions if key[0].startswith("https://one.test/")}
    original = {key for key in expected(0) if key[0] == "https://one.test/plain"}
    assert set(missions) == all_versions - original
    assert keys == all_versions
    print(json.dumps(proof), flush=True)


if __name__ == "__main__":
    main()
