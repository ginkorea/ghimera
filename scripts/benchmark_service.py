"""Compare long-lived Linux collectors with identical synthetic replay missions."""

import argparse
import json
import os
import statistics
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native/tests"))
from test_service_command import fixture  # noqa: E402


def usage(pid):
    root = Path("/proc") / str(pid)
    fields = (root / "stat").read_text().rsplit(")", 1)[1].split()
    cpu = (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
    peak = int((root / "status").read_text().split("VmHWM:")[1].split()[0])
    writes = int((root / "io").read_text().split("write_bytes:")[1].split()[0])
    return cpu, peak, writes


def measure(binary, workers, count, monitor):
    with fixture(binary) as f:
        f.settings(f"[jobs]\nmax_active_jobs = {workers}\n")
        for name in f.names:
            f.free(name)
        start = time.perf_counter()
        with f.running() as proc:
            startup = time.perf_counter() - start
            configs = [f.http("POST", "/v1/configurations", dict(id=name, mode="mission", recipe=name,
                              max_requests=50, max_seconds=60), status=201) for name in f.names]

            def admit(n):
                config = configs[n % len(configs)]
                return f.http("POST", "/v1/collections", dict(configuration_id=config["id"],
                              revision=config["revision"], idempotency_key=f"sample-{n}"), status=202)

            f.reach(admit(count), "completed")
            before, _, written = usage(proc.pid)
            start = time.perf_counter()
            latencies = []
            jobs = []
            for i in range(count):
                submitted = time.perf_counter()
                jobs.append(admit(i))
                if monitor:
                    f.http("GET", "/v1/operations")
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
            stored = sum(p.stat().st_size for p in (f.root / "state").rglob("*") if p.is_file())
            for job in jobs:
                f.items(job)
            return dict(binary=binary, concurrency=workers, monitor=monitor, missions=count,
                        ready_ms=startup * 1000, median_submit_ms=statistics.median(latencies),
                        items_per_second=count * 2 / elapsed, seconds=elapsed, cpu_seconds=cpu - before,
                        peak_rss_kib=peak, state_bytes=stored, write_bytes=writes - written)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", nargs="+")
    parser.add_argument("--count", type=int, default=24)
    parser.add_argument("--pairs", type=int, default=3)
    parser.add_argument("--monitor", action="store_true", help="poll operations on the last binary per submission")
    args = parser.parse_args()
    for width in (1, 3):
        runs = [(name, False) for name in args.binaries]
        if args.monitor:
            runs.append((args.binaries[-1], True))
        for i in range(args.pairs):
            for name, monitor in runs[::(-1 if i % 2 else 1)]:
                print(json.dumps(measure(name, width, args.count, monitor)), flush=True)
