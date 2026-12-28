"""Compare long-lived Linux collectors with identical synthetic replay missions."""

import argparse
import json
import math
import os
import statistics
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native/tests"))
from test_service_command import fixture, wait_until  # noqa: E402


def distribution(values):
    return {
        "median_ms": round(statistics.median(values), 3),
        "p95_ms": round(sorted(values)[math.ceil(0.95 * len(values)) - 1], 3),
    }


def write_calls(pid):
    counters = io_for_pid(pid)
    return counters["syscw"], counters["wchar"]


def usage(pid):
    root = Path("/proc") / str(pid)
    fields = (root / "stat").read_text().rsplit(")", 1)[1].split()
    cpu = (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
    peak = int((root / "status").read_text().split("VmHWM:")[1].split()[0])
    writes = int((root / "io").read_text().split("write_bytes:")[1].split()[0])
    return cpu, peak, writes


def io_for_pid(pid):
    counts = (Path("/proc") / str(pid) / "io").read_text().splitlines()
    return {k: int(v) for k, v in (row.split(": ") for row in counts)}


def io(proc):
    return io_for_pid(proc.pid)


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


def measure(binary, workers, count, monitor, limits=False, idle=0):
    with fixture(binary) as f:
        policy = f"[resources]\nmax_active = {workers}\n" if limits else ""
        f.settings(f"[jobs]\nmax_active_jobs = {workers}\n" + policy)
        for name in f.names:
            f.free(name)
        start = time.perf_counter()
        with f.running() as proc:
            initial_cpu, _, startup_writes = usage(proc.pid)
            startup = time.perf_counter() - start
            initial = io(proc)
            if idle:
                time.sleep(idle)
            idle_cpu = usage(proc.pid)[0] - initial_cpu
            before_jobs = io(proc)
            configs = [
                f.http(
                    "POST",
                    "/v1/configurations",
                    dict(id=name, mode="mission", recipe=name, max_requests=50, max_seconds=60),
                    status=201,
                )
                for name in f.names
            ]

            def admit(n):
                config = configs[n % len(configs)]
                return f.http(
                    "POST",
                    "/v1/collections",
                    dict(
                        configuration_id=config["id"],
                        revision=config["revision"],
                        idempotency_key=f"sample-{n}",
                    ),
                    status=202,
                )

            f.reach(admit(count), "completed")
            before, _, written = usage(proc.pid)
            calls, chars = write_calls(proc.pid)
            start = time.perf_counter()
            groups = {}
            latencies = []
            admission = []
            jobs = []
            for i in range(count):
                submitted = time.perf_counter()
                jobs.append(admit(i))
                admission.append(1000 * (time.perf_counter() - submitted))
                if monitor:
                    groups = f.http("GET", "/v1/operations").get("group_commits", {})
                latencies.append(1000 * (time.perf_counter() - submitted))
            while True:
                states = f.http("GET", "/health")["states"]
                if states.get("completed", 0) == count + 1:
                    break
                if states.get("failed", 0) or time.perf_counter() - start > 90:
                    raise RuntimeError(states)
                time.sleep(0.01)
            elapsed = time.perf_counter() - start
            cpu, peak, writes = usage(proc.pid)
            after_calls, after_chars = write_calls(proc.pid)
            stored = sum(p.stat().st_size for p in (f.root / "state").rglob("*") if p.is_file())
            # Inspect completed receipts after the timed interval. The two replay pages
            # have fixed bodies. Robots requests remain part of the host counters.
            requests = page_bytes = 0
            queue, processing, completion = [], [], []
            for i, job in enumerate(jobs):
                route = f"/v1/collections/{job['id']}/runs"
                (run,) = f.http("GET", route)["items"]
                result = f.http("GET", route + "/" + run["id"])
                receipt = result["receipt"]
                assert receipt["feed"]["written"] == 2
                queued, active, finished = (
                    result[key] for key in ("queued_at", "started_at", "finished_at")
                )
                assert queued <= active <= finished
                queue.append(1000 * (active - queued))
                processing.append(1000 * (finished - active))
                completion.append(1000 * (finished - queued))
                requests += sum(host["requests"] for host in receipt["hosts"])
                name = f.names[i % len(f.names)]
                for page in ("plain", f"held-{name}"):
                    page_bytes += (f.root / "bodies" / f"{name}-{page}").stat().st_size
            wal_bytes = sum(file.stat().st_size for file in (f.root / "state").rglob("*-wal"))
            settled = io(proc)
            if idle:
                time.sleep(idle)
            drained = io(proc)
            final = final_io(proc)
            return dict(
                binary=binary,
                idle_before={k: before_jobs[k] - initial[k] for k in ("wchar", "write_bytes")},
                idle_after={k: drained[k] - settled[k] for k in ("wchar", "write_bytes")},
                shutdown={k: final[k] - drained[k] for k in final},
                total=final,
                concurrency=workers,
                monitor=monitor,
                limits=limits,
                grouped=groups,
                missions=count,
                requests=requests,
                fixture_page_bytes=page_bytes,
                idle_seconds=idle,
                idle_cpu_seconds=idle_cpu,
                admission=distribution(admission),
                p95_submit_ms=sorted(latencies)[math.ceil(0.95 * count) - 1],
                ready_ms=startup * 1000,
                median_submit_ms=statistics.median(latencies),
                queue=distribution(queue),
                processing=distribution(processing),
                completion=distribution(completion),
                items_per_second=count * 2 / elapsed,
                seconds=elapsed,
                cpu_seconds=cpu - before,
                peak_rss_kib=peak,
                state_bytes=stored,
                startup_write_bytes=startup_writes,
                write_bytes=writes - written,
                write_syscalls=after_calls - calls,
                write_chars=after_chars - chars,
                wal_bytes=wal_bytes,
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", nargs="+")
    parser.add_argument("--count", type=int, default=24)
    parser.add_argument(
        "--widths",
        type=int,
        choices=range(1, 17),
        nargs="+",
        default=(1, 3),
        help="concurrent collection limits, with the same three replay workers",
    )
    parser.add_argument("--pairs", type=int, default=3)
    parser.add_argument(
        "--monitor-all",
        action="store_true",
        help="poll operations after each submission for every build",
    )
    parser.add_argument(
        "--monitor", action="store_true", help="poll operations on the last binary per submission"
    )
    parser.add_argument(
        "--limits", action="store_true", help="also run the final binary with shared limits"
    )
    parser.add_argument(
        "--all-limits", action="store_true", help="compare only builds with shared limits enabled"
    )
    parser.add_argument(
        "--idle", type=float, default=0, help="sample idle CPU over this many seconds"
    )
    parser.add_argument(
        "--min-relative", type=float, help="minimum throughput ratio to the first binary"
    )
    args = parser.parse_args()
    if args.count < 1 or args.pairs < 1 or args.idle < 0:
        parser.error("use positive counts and nonnegative idle seconds")
    for width in args.widths:
        runs = [(name, args.monitor_all, args.all_limits) for name in args.binaries]
        if args.monitor and not args.monitor_all:
            runs.append((args.binaries[-1], True, args.all_limits))
        if args.limits and not args.all_limits:
            runs.append((args.binaries[-1], False, True))
        rates = {run: [] for run in runs}
        for i in range(args.pairs):
            for run in runs[:: (-1 if i % 2 else 1)]:
                name, monitor, limits = run
                result = measure(name, width, args.count, monitor, limits, args.idle)
                rates[run].append(result["items_per_second"])
                print(json.dumps(result), flush=True)
        if args.min_relative is not None:
            floor = statistics.median(rates[runs[0]]) * args.min_relative
            for run in runs[1 : len(args.binaries)]:
                if statistics.median(rates[run]) < floor:
                    raise SystemExit(f"throughput regression at concurrency {width} for {run[0]}")
