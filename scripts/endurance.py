"""Exercise a local synthetic service under bounded load, including restart and live limits."""

import argparse
import contextlib
import hashlib
import json
import math
import subprocess
import time
from pathlib import Path

from benchmark_service import fixture, usage
from test_service_command import research_fixture, wait_until


@contextlib.contextmanager
def workload(binary, seconds, mixed):
    if not mixed:
        with fixture(binary) as f:
            yield f, ""
        return
    with research_fixture(binary, research_jobs=math.ceil(seconds / 5) + 10) as (f, _, _):
        policy = (f.root / "service.settings").read_text()
        yield f, policy[policy.index("[recovery]") :]


def check_research(f, run_id):
    done = wait_until(
        lambda: f.http("GET", "/runs/" + run_id),
        lambda job: job["phase"] in ("completed", "failed", "held"),
    )
    assert done["phase"] == "completed" and done["checkpoint"]["completed_rounds"] >= 1
    result = (f.root / "research" / (run_id + ".output") / "result.json").read_bytes()
    assert hashlib.sha256(result).hexdigest() == done["archive"]["result_sha256"]
    assert b"fixture-model-key" not in result


def exercise(binary, seconds, restart, max_rss, mixed=False, pause=0.35, min_missions=0):
    started = time.monotonic()
    batches = crashes = restarts = peak = descriptors = 0
    cpu = 0.0
    research = 0
    next_question = started
    with workload(binary, seconds, mixed) as (f, extra):
        f.settings(
            "[jobs]\nmax_active_jobs=3\nmax_jobs=32\nmax_queued=12\n"
            "[resources]\nmax_active=3\nmax_per_host=1\nmin_free_bytes=16777216\n"
            "min_free_inodes=8192\n"
            + ("reserved_research=1\nreserved_collection=1\n" if mixed else "")
            + extra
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
                    run_id = None
                    if mixed and time.monotonic() >= next_question:
                        run_id = f.http(
                            "POST",
                            "/runs",
                            {"intent": "What happened?", "languages": ["en"]},
                            status=202,
                        )["run_id"]
                        next_question = time.monotonic() + 5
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
                    if run_id is not None:
                        check_research(f, run_id)
                        research += 1
                    batches += 1
                    used, rss, _ = usage(proc.pid)
                    peak = max(peak, rss)
                    descriptors = max(
                        descriptors, len(list(Path(f"/proc/{proc.pid}/fd").iterdir()))
                    )
                    if peak > max_rss or descriptors > 128:
                        raise RuntimeError(dict(peak_rss_kib=peak, max_fds=descriptors))
                    now = time.monotonic()
                    finished = now - started >= seconds and batches * 6 >= min_missions
                    if now >= until or finished:
                        cpu += used
                        crashes += int(crash)
                        break
                    time.sleep(pause)
            elapsed = time.monotonic() - started
            print(
                json.dumps(
                    dict(
                        seconds=elapsed,
                        missions=batches * 6,
                        research=research,
                        restarts=restarts,
                        kills=crashes,
                        cpu_seconds=cpu,
                        peak_rss_kib=peak,
                        max_fds=descriptors,
                        available_inodes=ops["scheduler"]["available_inodes"],
                    )
                ),
                flush=True,
            )
            if finished and not crash:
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
    parser.add_argument("--mixed", action="store_true", help="add concurrent research on loopback")
    parser.add_argument("--pause", type=float, default=0.35, help="seconds between batches")
    parser.add_argument("--min-missions", type=int, default=0, help="minimum bounded mission count")
    args = parser.parse_args()
    if args.seconds <= 0 or args.restart <= 0 or args.pause < 0 or args.min_missions < 0:
        parser.error("use positive durations and nonnegative pauses and counts")
    if args.mixed and args.min_missions:
        parser.error("use --seconds to size the research workload")
    exercise(
        args.binary,
        args.seconds,
        args.restart,
        args.max_rss_kib,
        args.mixed,
        args.pause,
        args.min_missions,
    )
