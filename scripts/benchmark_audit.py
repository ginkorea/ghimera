"""Time whole-installation checks on the same fenced synthetic evidence."""

import argparse
import json
import resource
import time
from pathlib import Path

from benchmark_service import distribution

from control_fixtures import request, wait_until  # isort: skip
from control_resilience import fenced, maintenance  # isort: skip
from test_service_command import research_fixture  # isort: skip


def audit(binary, root):
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    begin = time.monotonic()
    result = maintenance(binary, "bundle", "audit", root)
    elapsed = time.monotonic() - begin
    end = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu = end.ru_utime + end.ru_stime - before.ru_utime - before.ru_stime
    return result, 1000 * elapsed, 1000 * cpu


def compare(current, previous, studies, pairs):
    with research_fixture(current, research_jobs=1) as (f, server, _):
        f.free("one")
        with f.running("--raw-store"):
            job = f.mission("one")
            f.reach(job, "completed")
            f.items(job)
            for n in range(studies):
                run = f.http(
                    "POST",
                    "/runs",
                    dict(intent=f"What happened at port {n}?", languages=["en"]),
                    status=202,
                )["run_id"]
                wait_until(
                    lambda run=run: f.http("GET", "/runs/" + run),
                    lambda r: r["phase"] == "completed",
                    timeout=30,
                )
                assert request(f.sock, "operations/research/retire", dict(run_id=run, apply=True))[
                    "applied"
                ]
        server.shutdown()
        runs = {"current": current}
        if previous:
            runs["previous"] = previous
        elapsed = {k: [] for k in runs}
        cpu = {k: [] for k in runs}
        with fenced(f) as root:
            digest = None
            for iteration in range(pairs):
                order = list(runs)
                if iteration % 2:
                    order.reverse()
                for label in order:
                    result, wall, used = audit(runs[label], root)
                    if digest is None:
                        digest = result["sha256"]
                    assert result["sha256"] == digest and result["pending_deliveries"] == 0
                    assert result["checked_originals"] == 2 and result["checked_batches"] > 0
                    if label == "current":
                        assert result["checked_research_archives"] == studies
                        assert result["checked_raw_links"] == 2
                    elapsed[label].append(wall)
                    cpu[label].append(used)
        print(
            json.dumps(
                dict(
                    studies=studies,
                    bytes=result["bytes"],
                    files=result["files"],
                    pairs=pairs,
                    samples={
                        k: dict(elapsed_ms=distribution(elapsed[k]), cpu_ms=distribution(cpu[k]))
                        for k in runs
                    },
                )
            )
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument(
        "--previous-bundle", type=Path, help="Optional earlier CLI with bundle support"
    )
    parser.add_argument("--studies", type=int, default=20)
    parser.add_argument("--pairs", type=int, default=9)
    args = parser.parse_args()
    if not __debug__ or min(args.pairs, args.studies) < 1:
        parser.error("enable assertions, use positive study and repetition counts")
    previous = str(args.previous_bundle.resolve()) if args.previous_bundle else None
    compare(str(args.binary.resolve()), previous, args.studies, args.pairs)
