"""Exercise a local synthetic service under bounded load, including restart and live limits."""

import argparse
import json
import subprocess
import time
from pathlib import Path

from benchmark_service import fixture, usage


def exercise(binary, seconds, restart, max_rss):
    started = time.monotonic()
    batches = crashes = restarts = peak = descriptors = 0
    cpu = 0.0
    with fixture(binary) as f:
        f.settings(
            "[jobs]\nmax_active_jobs=3\nmax_jobs=32\nmax_queued=12\n"
            "[resources]\nmax_active=3\nmax_per_host=1\nmin_free_bytes=16777216\n"
        )
        for name in f.names:
            # The replay runs through hours of synthetic requests in seconds.
            recipe = f.root / f"{name}.toml"
            recipe.write_text(recipe.read_text() + "\n[pace]\nhourly_cap=100000\n")
            f.free(name)
        watch = None
        while True:
            crash = restarts % 2 == 1
            with f.running(kill=crash) as proc:
                until = time.monotonic() + restart
                if watch is None:
                    config = f.http(
                        "POST",
                        "/v1/configurations",
                        dict(id="monitor", mode="standing", recipe="one"),
                        status=201,
                    )
                    watch = f.http(
                        "POST",
                        "/v1/collections",
                        dict(
                            configuration_id="monitor",
                            revision=config["revision"],
                            idempotency_key="watch",
                            run_now=True,
                        ),
                        status=202,
                    )
                scheduler = f.http("GET", "/v1/operations")["scheduler"]
                while True:
                    if batches % 4 == 0:
                        scheduler = f.http(
                            "POST",
                            "/v1/operations/limits",
                            {
                                "revision": scheduler["revision"],
                                "limits": dict(
                                    scheduler["limits"], max_active=2 if batches % 8 else 3
                                ),
                            },
                        )
                    if "active_run" not in f.http("GET", "/v1/collections/" + watch["id"]):
                        f.act(watch, "run_now", key=f"run-{batches}")
                    jobs = [
                        f.mission(name, f"job-{batches}-{i}") for i, name in enumerate(f.names * 2)
                    ]
                    ops = f.http("GET", "/v1/operations")
                    assert (
                        ops["scheduler"]["active"] <= 3 and not ops["scheduler"]["storage_pressure"]
                    )
                    for job in jobs:
                        f.reach(job, "completed")
                        f.items(job)
                        f.act(job, "forget")
                    batches += 1
                    used, rss, _ = usage(proc.pid)
                    peak = max(peak, rss)
                    descriptors = max(
                        descriptors, len(list(Path(f"/proc/{proc.pid}/fd").iterdir()))
                    )
                    if peak > max_rss or descriptors > 128:
                        raise RuntimeError(dict(peak_rss_kib=peak, max_fds=descriptors))
                    now = time.monotonic()
                    if now >= until or now - started >= seconds:
                        cpu += used
                        crashes += int(crash)
                        break
                    time.sleep(0.35)
            elapsed = time.monotonic() - started
            print(
                json.dumps(
                    dict(
                        seconds=elapsed,
                        missions=batches * 6,
                        restarts=restarts,
                        kills=crashes,
                        cpu_seconds=cpu,
                        peak_rss_kib=peak,
                        max_fds=descriptors,
                    )
                ),
                flush=True,
            )
            if elapsed >= seconds and not crash:
                break
            restarts += 1
        state = f.root / "state"
        audit = json.loads(subprocess.check_output([binary, "maintenance", "audit", str(state)]))
        print(json.dumps(audit), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--seconds", type=float, default=300)
    parser.add_argument("--restart", type=float, default=60)
    parser.add_argument("--max-rss-kib", type=int, default=262144)
    args = parser.parse_args()
    exercise(args.binary, args.seconds, args.restart, args.max_rss_kib)
