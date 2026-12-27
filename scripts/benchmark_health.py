"""Measure retained evidence accounting separately from admission and collection."""

import argparse
import json
import time
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from benchmark_arrivals import admit, replay, settle, verify
from benchmark_service import usage
from control_fixtures import request
from sustained_report import ROOT, digest, distribution
from test_service_command import fixture

PLAN = json.loads((ROOT / "native/tests/fixtures/resilience-health.json").read_bytes())


def inspect(f, proc, count):
    root = f.root / "state/missions"
    size = sum(p.stat().st_size for p in root.rglob("*") if not p.is_symlink() and p.is_file())
    before = usage(proc.pid)[0]
    samples = []
    for _ in range(PLAN["repeated_reads"] + 1):
        start = time.perf_counter()
        health = f.http("GET", "/health")
        samples.append(1000 * (time.perf_counter() - start))
        assert health["retained_archive_bytes"] == size and health["jobs"] == 0
    return dict(
        admissions=count,
        bytes=size,
        first_ms=round(samples[0], 3),
        repeated_ms=distribution(samples[1:]),
        cpu_seconds=round(usage(proc.pid)[0] - before, 3),
    )


def run(binary):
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

            for count in PLAN["sizes"]:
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
        assert proof["byte_matches"] == PLAN["final_originals"]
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
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    print(json.dumps(run(args.binary.resolve())))
