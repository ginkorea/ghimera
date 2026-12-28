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

from benchmark_service import measure as service
from benchmark_service import usage
from control_delegation import read_items
from control_resilience import fenced, maintenance
from portable_research import native_service
from sustained import install, research_fixture, start_watch, wait_until, wave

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
                    else:
                        target.update(writes=1, logical=int(count), write_ns=nanos)
    assert counters["wal"]["syncs"] and counters["database"]["writes"]
    return counters


def io(proc):
    counts = (Path("/proc") / str(proc.pid) / "io").read_text().splitlines()
    return {k: int(v) for k, v in (row.split(": ") for row in counts)}


def final_io(proc):
    proc.terminate()
    wait_until(
        lambda: os.waitid(os.P_PID, proc.pid, os.WNOWAIT | os.WNOHANG | os.WEXITED),
        bool,
        timeout=30,
    )
    metrics = io(proc)
    assert proc.wait() == 0
    return metrics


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


def measure(binary, cycles, tracer, slow_reader=False, monitor=False, native_only=False):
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
                        (f.root / "bodies/one-plain").write_text(f"<article>Notice {i}</article>")
                        f.http(
                            "POST",
                            route + "/actions",
                            dict(action="run_now", idempotency_key=f"refresh-{i}"),
                            status=202,
                        )
                        durations.append(wave(f, i)[1])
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
            watches = read_items(f.root / "out")
            assert len(watches) == 2 + cycles, len(watches)
            missions = []
            for folder in (f.root / "state/missions").iterdir():
                rows = read_items(folder)
                assert len(rows) == 2
                missions.extend(rows)
            assert len(missions) == 12 * cycles
            versions = {(row["url"], row["watch"]["body_sha256"]) for row in watches + missions}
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
                ready_seconds=init,
                cycles=cycles,
                steady_cpu=cpu - usage_before[0],
                rss_kib=rss,
                wal_peak_bytes=peak,
                stats=stats,
                watches=len(watches),
                private=len(missions),
                studies=cycles,
                versions=len(versions),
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--cycles", type=int, default=8)
    parser.add_argument("--tracer", type=Path)
    parser.add_argument("--slow-reader", action="store_true")
    parser.add_argument("--monitor", action="store_true")
    parser.add_argument("--native-only", action="store_true")
    parser.add_argument("--bounded", type=int)
    args = parser.parse_args()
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
            )
        )
    )
