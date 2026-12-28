"""Time shared reader contracts using the same replay cases on both native builds."""

import argparse
import contextlib
import hashlib
import json
import os
import statistics
import subprocess
import sys
import time
from pathlib import Path

# Test modules operate on synthetic hosts and disposable state.
TESTS = Path(__file__).resolve().parents[1] / "native" / "tests"
sys.path.insert(0, str(TESTS))
import control_delegation as delegation  # noqa: E402
import test_control as services  # noqa: E402

# Case names in the predecessor are also part of the frozen inventory.
INVENTORY = json.loads((TESTS / "fixtures/reader-cases.json").read_bytes())
NATIVE = INVENTORY["native"]
SERVICES = {
    **{key: getattr(services, name) for key, name in INVENTORY["services"].items()},
    "mtproto_channels": lambda binary: delegation.dedicated(binary, delegation.session),
}
CASES = [*NATIVE, *SERVICES]


def measure(folder, name):
    start = time.monotonic_ns()
    if name in NATIVE:
        job = subprocess.run(
            [folder / "ghn_tests", NATIVE[name]], capture_output=True, check=True, timeout=60
        )
        assert job.stderr.splitlines()[-1] == b"1 tests, 0 failures", job.stderr
    else:
        with contextlib.redirect_stdout(sys.stderr):
            SERVICES[name](str(folder / "ghimera-native"))
    return (time.monotonic_ns() - start) / 1e6


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("current", type=Path)
    parser.add_argument("--against", type=Path)
    parser.add_argument("--case", choices=CASES, action="append")
    parser.add_argument("--runs", type=int, default=5)
    args = parser.parse_args()
    if not __debug__ or args.runs < 1:
        parser.error("enable assertions and choose a positive trial count")
    folders = [d.resolve() for d in (args.against, args.current) if d]
    fingerprints = [
        {
            exe: hashlib.sha256((folder / exe).read_bytes()).hexdigest()
            for exe in ("ghimera-native", "ghn_tests")
        }
        for folder in folders
    ]
    for case in args.case or CASES:
        series = [[] for _ in folders]
        for run in range(args.runs + 1):
            for i in range(len(folders))[:: -1 if run % 2 else 1]:
                elapsed = measure(folders[i], case)
                if run:
                    series[i].append(round(elapsed, 4))
        print(
            json.dumps(
                dict(
                    case=case,
                    builds=fingerprints,
                    cpu_set=sorted(os.sched_getaffinity(0)),
                    samples_ms=series,
                    median_ms=list(map(statistics.median, series)),
                )
            ),
            flush=True,
        )


if __name__ == "__main__":
    main()
