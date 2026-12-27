"""Measure retained evidence accounting separately from admission and collection."""

import argparse
import hashlib
import json
import os
import sys
import time
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from benchmark_arrivals import admit, replay, settle, verify
from benchmark_service import usage
from control_fixtures import request, wait_until
from control_turnover import requests
from sustained_report import ROOT, digest, distribution
from test_service_command import fixture

PLAN = json.loads((ROOT / "native/tests/fixtures/resilience-health.json").read_bytes())


def independent_size(path):
    if not path.exists():
        return 0
    size = 0
    stack = [path]
    while stack:
        with os.scandir(stack.pop()) as items:
            for item in items:
                if item.is_dir(follow_symlinks=False):
                    stack.append(item.path)
                elif item.is_file(follow_symlinks=False):
                    size += item.stat(follow_symlinks=False).st_size
    return size


def inspect(f, proc, count, jobs=0, *, phase="settled"):
    root = f.root / "state/missions"
    started = time.monotonic()
    size = independent_size(root)
    walk_seconds = time.monotonic() - started
    before = usage(proc.pid)[0]
    samples = []
    for _ in range(PLAN["repeated_reads"] + 1):
        start = time.perf_counter()
        health = f.http("GET", "/health")
        samples.append(1000 * (time.perf_counter() - start))
        assert health["retained_archive_bytes"] == size and health["jobs"] == jobs, (
            phase,
            size,
            health["retained_archive_bytes"],
            health["jobs"],
        )
    return dict(
        admissions=count,
        phase=phase,
        walk_seconds=walk_seconds,
        bytes=size,
        first_ms=round(samples[0], 3),
        repeated_ms=distribution(samples[1:]),
        cpu_seconds=round(usage(proc.pid)[0] - before, 3),
    )


def lifecycle(f, proc, configs, keys, committed):
    # Hold a real mission while the private delivery directory is unavailable.
    index = len(keys)
    config = configs[index % len(configs)]
    count = index + 1
    job = hashlib.sha256(f"collection:arrival-{index}".encode()).hexdigest()[:32]
    root = f.root / "state/missions"
    private = root / job
    private.mkdir(parents=True, mode=0o700)
    block = private / "evidence"
    block.touch()
    site = config["id"]
    (f.root / f"free-held-{site}").unlink()
    (f.root / f"began-held-{site}").unlink(missing_ok=True)
    assert admit(f.sock, config, index) == (job, None)
    keys.append((config, index, job))
    committed[job] = site
    f.began(site)
    samples = [inspect(f, proc, count, 1, phase="active")]
    f.free(site)
    mission = dict(id=job)
    f.reach(mission, "completed")
    assert request(f.sock, "metrics")["outbox"]["items"] == 2
    samples.append(inspect(f, proc, count, 1, phase="pending"))
    calls = requests(f)

    def retry(key):
        run = f.act(mission, "retry_delivery", key=key)
        row = wait_until(
            lambda: request(f.sock, f"collections/{job}/runs/{run['id']}"), lambda r: "receipt" in r
        )
        return row["receipt"]["feed"]

    assert retry("blocked")["delivery_pending"]
    samples.append(inspect(f, proc, count, 1, phase="retry_failed"))
    assert f.act(mission, "forget", status=409)["error"] == "delivery_pending"
    block.unlink()
    assert retry("available")["written"] == 2
    assert requests(f) == calls
    samples.append(inspect(f, proc, count, 1, phase="retry_verified"))
    assert f.act(mission, "forget")["state"] == "forgotten"
    samples.append(inspect(f, proc, count, phase="retired"))
    root.chmod(0)
    try:
        bad = f.http("GET", "/health")
        assert (
            bad["retained_archive_bytes"] == -1
            and bad["retained_archive_error"] == "measurement_unavailable"
        )
    finally:
        root.chmod(0o700)
    samples.append(inspect(f, proc, count, phase="readable"))
    assert all(s["bytes"] == samples[0]["bytes"] for s in samples[:3])
    assert all(s["bytes"] == samples[-1]["bytes"] for s in samples[3:])
    assert samples[-1]["bytes"] > samples[0]["bytes"]
    return samples


def run(binary, *, sizes=None):
    trials, keys, committed = [], [], {}
    with fixture(str(binary)) as f:
        f.settings(f"[jobs]\nmax_active_jobs={PLAN['active']}\nmax_jobs=32\n")
        for name in f.names:
            f.free(name)
            with (f.root / f"{name}.toml").open("a") as recipe:
                recipe.write("\n[pace]\nhourly_cap=100000\n")
        with f.running() as proc:
            configs = [
                request(
                    f.sock,
                    "configurations",
                    dict(id=n, mode="mission", recipe=n, max_requests=50, max_seconds=60),
                    201,
                )
                for n in PLAN["source_site_cycle"]
            ]

            def grow(goal):
                with ThreadPoolExecutor(max_workers=1) as pool:
                    pending = deque()
                    for i in range(len(keys), goal):
                        config = configs[i % len(configs)]
                        job, error = admit(f.sock, config, i)
                        assert not error and job not in committed
                        committed[job] = config["id"]
                        keys.append((config, i, job))
                        pending.append(pool.submit(settle, f.sock, job, time.monotonic()))
                        if len(pending) >= 10:
                            pending.popleft().result()
                    for result in pending:
                        result.result()

            for count in sizes or PLAN["sizes"]:
                if sizes:
                    grow(count - 1)
                    trials.append(inspect(f, proc, count - 1, phase="before_admission"))
                    trials.extend(lifecycle(f, proc, configs, keys, committed))
                    print(json.dumps(trials[-1]), file=sys.stderr, flush=True)
                else:
                    grow(count)
                    trials.append(inspect(f, proc, count))
        with f.running() as proc:
            restart = inspect(f, proc, len(keys))
            assert restart["bytes"] == trials[-1]["bytes"]
            grow(len(keys) + PLAN["extra_after_restart"])
            updated = inspect(f, proc, len(keys))
            assert updated["bytes"] > restart["bytes"]
        repeated = replay(f, keys)
        proof = verify(binary, f.root / "state", committed)
        expected = (
            2 * (sizes[-1] + PLAN["extra_after_restart"]) if sizes else PLAN["final_originals"]
        )
        assert proof["byte_matches"] == expected
        return dict(
            binary_sha256=digest(binary),
            samples=trials,
            restart=restart,
            updated=updated,
            replay=repeated,
            **proof,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--scale", choices=["short", "qualification"])
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    sizes = None
    if args.scale:
        sizes = (
            [10, 20, 40]
            if args.scale == "short"
            else json.loads((ROOT / "native/tests/fixtures/portable.json").read_bytes())[
                "mission_health"
            ]
        )
    print(json.dumps(run(args.binary.resolve(), sizes=sizes)))
