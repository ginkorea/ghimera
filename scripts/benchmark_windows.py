"""Measure complete historical windows through a single native service and HTTP publisher."""

import argparse
import gzip
import json
import time
from collections import Counter
from pathlib import Path

from benchmark_artifacts import storage
from benchmark_history import receipt
from benchmark_service import distribution, usage, write_calls

from artifact_samples import URL, packed, sha, warc  # isort: skip
from control_artifacts import configure, launch, site
from control_delegation import read_items, research_fixture
from test_service_command import Models

PLAN = json.loads((Path(__file__).parents[1] / "native/tests/fixtures/portable.json").read_text())
SPAN = 4000


def data(first, n):
    return b"".join(
        json.dumps({"id": str(i), "value": f"Port {i}"}).encode() + b"\n"
        for i in range(first, first + n)
    )


class Publisher(Models):
    def do_GET(self):
        s = self.server
        path = self.path.lstrip("/")
        if path not in s.files:
            return super().do_GET()
        body = s.files[path]
        tag = '"' + sha(body) + '"'
        code = 200
        span = self.headers.get("Range")
        conditional = self.headers.get("If-None-Match")
        if span:
            lo, hi = map(int, span.removeprefix("bytes=").split("-"))
            assert 0 <= lo <= hi < len(body)
            body = body[lo : hi + 1]
            code = 206
        elif conditional == tag:
            body = b""
            code = 304
        s.answers.append((path, code, len(body), span, conditional))
        self.send_response(code)
        if span:
            self.send_header("Content-Range", f"bytes {lo}-{hi}/{len(s.files[path])}")
        self.send_header("ETag", tag)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)


def archive(files, start, fmt):
    # A permission for exactly one URI, four distinct captures among 4,000
    # index rows, one duplicated selection and a forward revisit per index.
    chunk = start // SPAN
    stem = f"harbour-{chunk}"
    index, member = f"{stem}.{fmt}", f"{stem}.warc.gz"
    lines = [" CDX b a k S V g"] if fmt == "cdx" else []
    contents = bytearray()
    expected = {}

    def line(target, stamp, size, offset):
        if fmt == "cdx":
            return f"{stamp} {target} - {size} {offset} {member}"
        meta = dict(url=target, filename=member, offset=offset, length=size)
        return f"org,example)/port {stamp} {json.dumps(meta)}"

    for i in (2, 1, 3, 4):
        value = f"Harbour {chunk} {1 if i == 2 else i}"
        block = warc(i, value, revisit=1 if i == 2 else 0)
        block = block.replace(b"-00000000000", f"-{chunk:011}".encode())
        payload = packed(block)
        entry = line(URL, f"2020010203040{4 + i}", len(payload), len(contents))
        lines += [entry] * (2 if i == 2 else 1)
        expected[sha(payload)] = value
        contents.extend(payload)
    for i in range(start, start + SPAN - 5):
        other = f"https://example.org/other/{i}"
        block = warc(1, "Out of scope", url=other)
        payload = packed(block.replace(b"-000000000001>", f"-{i + 1000000:012}>".encode()))
        lines.append(line(other, "20200102030405", len(payload), len(contents)))
        contents.extend(payload)
    files[index] = ("\n".join(lines) + "\n").encode()
    files[member] = bytes(contents)
    return index, dict(target=URL, members=[member]), expected


def partition(files, start):
    parts = []
    for i in range(2):
        name = f"part-{start}-{i}.jsonl.gz"
        files[name] = packed(data(start + i * SPAN // 2, SPAN // 2))
        parts.append(dict(path=name, sha256=sha(files[name]), format="jsonl"))
    index = f"release-{start}.json"
    files[index] = json.dumps(dict(release=str(start), parts=parts)).encode()
    return index, dict(members=[p["path"] for p in parts]), {}


def configure_windows(f, server, base, count, fmt, reuse):
    server.RequestHandlerClass = Publisher
    server.files, server.answers = {}, []
    catalog, path, opts = configure(f, server, base, site("ports", "jsonl"))
    del catalog["delegations"]
    address = base.replace("127.0.0.1", "localhost.localdomain")
    example = catalog["profiles"]["collect"]
    example["options"] = dict(pace=dict(min_delay_seconds=1, max_delay_seconds=1))
    if fmt == "jsonl":
        spec = next(item for item in PLAN["imports"] if item["rows"] == count)
        source = data(0, count)
        blob = packed(source)
        assert len(source) == spec["expanded"] and len(blob) == spec["bytes"]
        assert sha(blob) == spec["sha256"]
        server.files["ports.jsonl.gz"] = blob
    jobs = []
    for first in range(0, count, SPAN):
        if fmt == "jsonl":
            name = "ports.jsonl.gz"
            args = dict(first_line=first + 1, last_line=first + SPAN, source_sha256=spec["sha256"])
            expected = {}
        elif fmt == "export":
            name, args, expected = partition(server.files, first)
        else:
            name, args, expected = archive(server.files, first, fmt)
        if reuse:
            args["revalidate_pinned"] = True
        source = site(name, fmt, max_objects=SPAN + 1, **args)
        source.update(max_items_per_run=SPAN + 1, hosts=["localhost.localdomain"])
        source["seeds"][0]["url"] = address + "/" + name
        label = "window-" + str(first)
        catalog["sites"][label] = source
        catalog["profiles"][label] = dict(example, sites=[label])
        jobs.append((label, first, name, expected))
    catalog["sites"]["port"] = catalog["sites"]["window-0"]
    path.write_text(json.dumps(catalog))
    return opts, jobs


def verify(folder, first, name, expected, files, fmt):
    items = read_items(folder)
    assert len(items) == (len(expected) or SPAN + (fmt == "export")), len(items)
    seen, raw = set(), {}
    hashes = {name: sha(files[name])}
    for row in items:
        meta = row["provider_record"]["artifact"]
        path = row["provider_record"]["raw"]["key"]
        if path not in raw:
            raw[path] = sha(gzip.decompress((folder / path).read_bytes()))
        digest = raw[path]
        assert digest == meta["source_sha256"] == row["watch"]["body_sha256"]
        assert row["version"] == 1
        if expected:
            assert digest not in seen and expected[digest] == row["text"]
            assert meta["target"] == URL and meta["index_sha256"] == hashes[name]
            seen.add(digest)
            continue
        if row["title"] == "manifest":
            assert fmt == "export" and sha(files[name]) == digest
            continue
        key = int(meta["key"])
        assert key not in seen
        seen.add(key)
        assert json.loads(row["text"]) == dict(id=str(key), value=f"Port {key}")
        assert meta["row"] == (key % (SPAN // 2) if fmt == "export" else key) + 1
        part = meta["part"] if fmt == "export" else name
        if part not in hashes:
            hashes[part] = sha(files[part])
        assert digest == hashes[part]
        if fmt == "export":
            assert meta["manifest_sha256"] == hashes[name]
    assert seen == (set(expected) if expected else set(range(first, first + SPAN)))
    return len(items)


def exercise(binary, count, fmt, reuse):
    with research_fixture(binary) as (f, server, base):
        opts, jobs = configure_windows(f, server, base, count, fmt, reuse)
        totals = Counter()
        durations = []
        checks = []
        with f.running(*opts, replay=False) as proc:
            cpu0, _, io0 = usage(proc.pid)
            _, chars0 = write_calls(proc.pid)
            for label, first, name, expected in jobs:
                started = time.monotonic()
                job = launch(f, label, label)
                f.reach(job, "completed")
                report = receipt(f, job)
                (site_counts,) = report["sites"].values()
                assert not report["refusals"], report["refusals"]
                assert site_counts["artifact_complete"] == 1
                totals.update(
                    {
                        k: v
                        for k, v in site_counts.items()
                        if k.startswith(("artifact_", "archive_"))
                    }
                )
                durations.append(1000 * (time.monotonic() - started))
                checks.append((f.root / "state/missions" / job["id"], first, name, expected))
            cpu, peak, io = usage(proc.pid)
            _, chars = write_calls(proc.pid)
        read = sum(verify(*args, server.files, fmt) for args in checks)
        wire = sum(r[2] for r in server.answers)
        status = Counter(r[1] for r in server.answers)
        assert totals["artifact_records"] == read
        assert totals["artifact_bytes"] == wire
        if fmt == "jsonl":
            assert status[304] == (len(jobs) - 1 if reuse else 0), status
            assert status[200] + status[304] == len(jobs)
            assert wire == len(server.files["ports.jsonl.gz"]) * status[200]
            if reuse:
                assert totals["artifact_expanded_bytes"] == len(data(0, count))
                assert totals["artifact_scanned_bytes"] < 1.1 * len(data(0, count))
        elif fmt == "export":
            assert status == {200: len(jobs) * 3}
        else:
            assert totals["archive_duplicate_range"] == len(jobs)
            assert status == {200: len(jobs), 206: len(jobs) * 4}
        return dict(
            format=fmt,
            input_rows=count,
            verified=read,
            reuse=reuse,
            seconds=sum(durations) / 1000,
            window=distribution(durations),
            cpu=cpu - cpu0,
            peak_kib=peak,
            write_chars=chars - chars0,
            write_bytes=io - io0,
            status=status,
            publisher_bytes=sum(map(len, server.files.values())),
            wire=wire,
            retransmitted=wire - len(server.files["ports.jsonl.gz"]) if fmt == "jsonl" else 0,
            retained_bytes=storage(f.root / "state"),
            counters=totals,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument(
        "--rows", type=int, choices=[p["rows"] for p in PLAN["imports"]], default=12000
    )
    parser.add_argument("--format", choices=("jsonl", "cdx", "cdxj", "export"), default="jsonl")
    parser.add_argument("--reuse", action="store_true")
    args = parser.parse_args()
    if not __debug__ or args.reuse and args.format not in ("jsonl", "export"):
        parser.error("enable assertions, use --reuse with pinned JSONL or export")
    print(json.dumps(exercise(args.binary, args.rows, args.format, args.reuse)))
