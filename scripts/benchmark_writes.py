"""Attribute producer writes through final drain and independently verify the mixed work."""

import argparse
import collections
import contextlib
import hashlib
import json
import os
import re
import shlex
import sqlite3
import tempfile
import time
from pathlib import Path

from benchmark_service import distribution, final_io, io, usage
from benchmark_service import measure as service
from control_delegation import read_items
from control_resilience import fenced, maintenance
from portable_research import native_service
from sustained import install, research_fixture, start_watch, wait_until, wave
from verify_sustained_inventory import expected, sha

LINE = re.compile(
    r"^([0-9.]+) (\w+)\((\d+)<(.*?)>(?:\(deleted\))?[,)].*\s=\s+([0-9]+) <([0-9.]+)>$"
)


def kind(path):
    if path.endswith("-wal"):
        return "wal"
    if path.endswith(".sqlite3"):
        return "database"
    if path.endswith(("-shm", "-journal")):
        return "sqlite_other"
    if "/runs/" in path:
        return "journal"
    if "/research/" in path:
        return "research"
    if "/missions/" in path or "/out/" in path:
        return "delivery"
    if not path.startswith("/"):
        return "ipc"
    return "other"


def parse(folder, start, end):
    counters = collections.defaultdict(collections.Counter)
    delays = collections.defaultdict(list)
    for file in folder.glob("trace.*"):
        with file.open() as stream:
            for line in stream:
                found = LINE.match(line)
                if not found:
                    if (
                        line
                        and line[0].isdecimal()
                        and " = -1 " not in line
                        and "+++" not in line
                        and "---" not in line
                    ):
                        raise ValueError(f"unexpected {line[:100]}")
                    continue
                at, call, _, path, count, seconds = found.groups()
                name = kind(path)
                group = (
                    "warmup" if float(at) < start else ("drain" if float(at) >= end else "steady")
                )
                for tag in {name, "all", group, group + "." + name}:
                    target = counters[tag]
                    nanos = round(float(seconds) * 1e9)
                    if call in {"fsync", "fdatasync"}:
                        target.update(syncs=1, sync_ns=nanos)
                        delays[tag].append(nanos / 1e6)
                    else:
                        target.update(writes=1, logical=int(count), write_ns=nanos)
    assert counters["wal"]["syncs"] and counters["database"]["writes"]
    for tag, samples in delays.items():
        counters[tag]["p95_sync_ms"] = distribution(samples)["p95_ms"]
    return counters


def db_stats(path):
    with contextlib.closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)) as db:
        info = {
            key: db.execute("PRAGMA " + key).fetchone()[0]
            for key in ("page_size", "page_count", "freelist_count")
        }
        for name in ("native_control", "items", "requests", "native_outbox"):
            info[name] = db.execute(f"SELECT count(*) FROM {name}").fetchone()[0]
        assert info["native_outbox"] == 0
        return info


def trace_command(root, tracer, binary):
    path = root / "profile"
    args = [
        tracer,
        "-D",
        "-ff",
        "-yy",
        "-qq",
        "-s",
        "0",
        "-ttt",
        "-T",
        "-e",
        "trace=write,writev,pwrite64,pwritev,pwritev2,fsync,fdatasync",
        "-o",
        root / "trace",
        binary,
    ]
    path.write_text("#!/bin/sh\nexec " + shlex.join(map(str, args)) + ' "$@"\n')
    path.chmod(0o700)
    return str(path)


def verify_editions(watches, missions, cycles, unchanged=False):
    """Check each submitted page, including repeated observations in separate jobs."""
    plain = "https://one.test/plain"
    originals = expected(0)
    watch = collections.Counter(key for key in originals if key[0].startswith("https://one.test/"))
    private = collections.Counter(
        {key: 2 * cycles for key in originals if unchanged or key[0] != plain}
    )
    for i in range(0 if unchanged else cycles):
        key = plain, sha(f"<article>Notice {i}</article>".encode())
        watch[key] += 1
        private[key] += 2

    def observed(rows):
        return collections.Counter((row["url"], row["watch"]["body_sha256"]) for row in rows)

    assert observed(watches) == watch and observed(missions) == private, "unexpected mixed evidence"
    versions = sorted(watch.keys() | private.keys())
    return len(versions), sha(json.dumps(versions).encode())


def measure(
    binary, cycles, tracer, slow_reader=False, monitor=False, native_only=False, unchanged=False
):
    with tempfile.TemporaryDirectory(dir="/tmp") as work:
        command = trace_command(Path(work), tracer, binary) if tracer else binary
        with research_fixture(str(command)) as (f, _, _):
            install(f)
            # Keep the watch in the mix without depending on the phase of the wall clock.
            file = f.root / "one.toml"
            file.write_text(file.read_text().replace("* * * * *", "0 0 29 2 *"))
            db = f.root / "state/watch-state.sqlite3"
            wal = Path(str(db) + "-wal")
            if native_only:
                # A distinct profile. These static pages need no fixture render worker.
                for name in f.names:
                    spec = f.root / (name + ".toml")
                    spec.write_text(
                        spec.read_text().replace("render_html = true", "render_html = false")
                    )
                controller = native_service(
                    f, ("--specs", f.root, "--allow-sources", "outlet_fetch")
                )
            else:
                controller = f.running()
            now = time.monotonic()
            with controller as proc:
                watch = start_watch(f)
                route = "/v1/collections/" + watch

                def settled():
                    wait_until(lambda: f.http("GET", route), lambda row: "active_run" not in row)

                settled()
                init = time.monotonic() - now
                usage_before = usage(proc.pid)
                before = io(proc)
                begin = time.time()
                peak = 0
                durations = []
                waiting = 0
                fds = 0
                groups = {}
                t0 = time.monotonic()
                with contextlib.ExitStack() as stack:
                    if slow_reader:
                        reader = stack.enter_context(
                            contextlib.closing(sqlite3.connect(db.as_uri() + "?mode=ro", uri=True))
                        )
                        reader.execute("BEGIN")
                        reader.execute("SELECT count(*) FROM items").fetchone()
                    for i in range(cycles):
                        if not unchanged:
                            (f.root / "bodies/one-plain").write_text(
                                f"<article>Notice {i}</article>"
                            )
                        f.http(
                            "POST",
                            route + "/actions",
                            dict(action="run_now", idempotency_key=f"refresh-{i}"),
                            status=202,
                        )
                        _, drain, queued = wave(f, i)
                        durations.append(drain)
                        waiting = max(waiting, queued)
                        fds = max(fds, len(os.listdir(f"/proc/{proc.pid}/fd")))
                        if monitor:
                            for _ in f.names:
                                groups = f.http("GET", "/v1/operations").get("group_commits", {})
                        settled()
                        peak = max(peak, wal.stat().st_size)
                elapsed = time.monotonic() - t0
                end = time.time()
                after = io(proc)
                cpu, rss, _ = usage(proc.pid)
                final = final_io(proc)
                through_exit = time.monotonic() - now
            watches = read_items(f.root / "out")
            assert len(watches) == 2 + (0 if unchanged else cycles), len(watches)
            missions = []
            for folder in (f.root / "state/missions").iterdir():
                rows = read_items(folder)
                assert len(rows) == 2
                missions.extend(rows)
            assert len(missions) == 12 * cycles
            versions, inventory = verify_editions(watches, missions, cycles, unchanged)
            with fenced(f) as installation:
                report = maintenance(binary, "bundle", "audit", installation)
                assert report["checked_research_archives"] == cycles
                assert (
                    report["checked_raw_links"] == 12 * cycles and report["pending_deliveries"] == 0
                )
            stats = db_stats(db)
            output = dict(
                binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                traced=bool(tracer),
                monitor=monitor,
                reader=slow_reader,
                native_only=native_only,
                seconds=elapsed,
                through_exit_seconds=through_exit,
                unchanged=unchanged,
                queue_peak=waiting,
                sampled_fds=fds,
                drain_time=distribution([t * 1000 for t in durations]),
                ready_seconds=init,
                cycles=cycles,
                steady_cpu=cpu - usage_before[0],
                rss_kib=rss,
                wal_peak_bytes=peak,
                stats=stats,
                watches=len(watches),
                private=len(missions),
                studies=cycles,
                versions=versions,
                inventory_sha256=inventory,
                startup=before,
                steady={k: after[k] - v for k, v in before.items()},
                drain={k: final[k] - v for k, v in after.items()},
                total=final,
                cycle_seconds=durations,
                grouped=groups,
            )
            if tracer:
                output["trace"] = parse(Path(work), begin, end)
            return output


def bounded(binary, count, tracer):
    with tempfile.TemporaryDirectory(dir="/tmp") as work:
        root = Path(work)
        tool = trace_command(root, tracer, binary)
        data = service(tool, 3, count, False, True)
        data.pop("binary")
        data["binary_sha256"] = hashlib.sha256(binary.read_bytes()).hexdigest()
        data["trace"] = parse(root, 0, float("inf"))
        return data


def paired(args):
    """Alternate order so concurrent load affects both builds throughout a comparison."""
    binaries = {"reference": args.against.resolve(), "candidate": args.binary.resolve()}
    for key in ("GHIMERA_STATE_PAGE_BYTES", "GHIMERA_RESULT_STORAGE"):
        os.environ.pop(key, None)
    for index in range(args.pairs):
        rows = []
        for role in reversed(binaries) if index % 2 else binaries:
            codec = args.reference_storage if role == "reference" else "gzip"
            os.environ.update(GHIMERA_JOURNAL_STORAGE=codec, GHIMERA_OUTBOX_STORAGE=codec)
            sample = measure(
                binaries[role],
                args.cycles,
                args.tracer,
                args.slow_reader,
                args.monitor,
                args.native_only,
                args.unchanged,
            )
            rows.append(dict(role=role, journal_and_outbox=codec, **sample))
        assert rows[0]["inventory_sha256"] == rows[1]["inventory_sha256"]
        print(json.dumps(dict(pair=index + 1, samples=rows), allow_nan=False), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--cycles", type=int, default=8)
    parser.add_argument("--tracer", type=Path)
    parser.add_argument("--slow-reader", action="store_true")
    parser.add_argument("--monitor", action="store_true")
    parser.add_argument("--native-only", action="store_true")
    parser.add_argument("--unchanged", action="store_true")
    parser.add_argument("--reference-storage", choices=("plain", "gzip"), default="plain")
    parser.add_argument("--bounded", type=int)
    parser.add_argument("--against", type=Path, help="run alternating plain and gzip mixed trials")
    parser.add_argument("--pairs", type=int, help="repetitions with --against (default 3)")
    args = parser.parse_args()
    if not __debug__ or args.cycles < 1 or (args.bounded is not None and args.bounded < 1):
        parser.error("enable assertions and use positive counts")
    if args.pairs is not None and (not args.against or args.pairs < 1):
        parser.error("use a positive --pairs value with --against")
    if args.bounded and args.unchanged:
        parser.error("--unchanged requires a mixed watch workload")
    if args.against:
        if args.bounded:
            parser.error("--against uses mixed work")
        args.pairs = args.pairs or 3
        paired(args)
        raise SystemExit
    if args.bounded:
        if args.native_only:
            parser.error("--native-only applies to mixed measurement")
        if not args.tracer:
            parser.error("bounded attribution requires --tracer")
        print(json.dumps(bounded(args.binary.resolve(), args.bounded, args.tracer)))
        raise SystemExit
    print(
        json.dumps(
            measure(
                args.binary.resolve(),
                args.cycles,
                args.tracer,
                args.slow_reader,
                args.monitor,
                args.native_only,
                args.unchanged,
            )
        )
    )
