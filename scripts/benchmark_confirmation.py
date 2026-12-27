"""Measure the second observation of a published original on Linux."""

import argparse
import json
import os
import sys
import time
from pathlib import Path
from unittest.mock import patch

from benchmark_service import usage, write_calls

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native/tests"))
from control_artifacts import idle, launch  # noqa: E402
from control_confirmation import RANGES, one  # noqa: E402
from control_delegation import research_fixture  # noqa: E402
from control_transfers import FILM, Publisher, film_source  # noqa: E402


def measure(binary):
    with research_fixture(str(binary)) as (f, server, base):
        server.RequestHandlerClass = Publisher
        _, _, options, store = film_source(f, server, base)
        original = store / FILM["sha256"]
        with (
            patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)),
            f.running(*options, replay=False) as process,
        ):
            watch = launch(f, "monitor", "publish", run_now=True)
            idle(f, watch)
            first = one(f.root / "out")
            stat = original.stat()
            assert server.calls == RANGES and original.read_bytes() == server.video
            server.calls.clear()

            pid = process.pid
            cpu, _, written = usage(pid)
            calls, logical = write_calls(pid)
            start = time.perf_counter()
            private = launch(f, "collect", "confirm")
            f.reach(private, "completed")
            elapsed = time.perf_counter() - start
            end_calls, end_logical = write_calls(pid)
            end_cpu, peak, end_written = usage(pid)

            assert server.calls == RANGES and one(f.root / "out") == first
            one(f.root / "state/missions")
            assert list(store.iterdir()) == [original] and original.read_bytes() == server.video
            assert (
                stat.st_ino == original.stat().st_ino
                and stat.st_mtime_ns == original.stat().st_mtime_ns
            )
            return dict(
                binary=str(binary),
                seconds=elapsed,
                cpu_seconds=end_cpu - cpu,
                process_peak_kib=peak,
                write_calls=end_calls - calls,
                logical_bytes=end_logical - logical,
                write_bytes=end_written - written,
                source_bytes=len(server.video),
                ranges=server.calls,
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("previous", type=Path)
    parser.add_argument("--pairs", type=int, default=5)
    args = parser.parse_args()
    if not __debug__ or args.pairs < 1:
        parser.error("enable assertions and request at least one pair")
    for pair in range(1, args.pairs + 1):
        order = [args.previous, args.candidate]
        if pair % 2 == 0:
            order.reverse()
        for app in order:
            print(json.dumps(dict(pair=pair, **measure(app.resolve()))), flush=True)
