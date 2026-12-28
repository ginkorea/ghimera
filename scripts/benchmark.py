"""Time replayable end-to-end native fixtures, including startup and local state."""

import argparse
import json
import re
import statistics
import subprocess
import time
from pathlib import Path

# Match the predecessor's exact test filters.
FIXTURE = Path(__file__).resolve().parents[1] / "native/tests/fixtures/reader-cases.json"
CASES = tuple(json.loads(FIXTURE.read_bytes())["latency"])


def sample(binary, group):
    start = time.perf_counter()
    run = subprocess.run([binary, group], stderr=subprocess.PIPE, text=True, check=True)
    elapsed = (time.perf_counter() - start) * 1000
    if not re.search(r"^1 tests, 0 failures$", run.stderr, re.M):
        raise SystemExit(f"Expected one passing case for {group}\n{run.stderr}")
    return elapsed


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--baseline", help="warm both executables and alternate their order")
    parser.add_argument("--runs", type=int)
    parser.add_argument("--case", action="append", choices=CASES)
    args = parser.parse_args()
    runs = args.runs if args.runs is not None else (21 if args.baseline else 7)
    if runs < 1:
        parser.error("--runs must be positive")
    for group in args.case or CASES:
        if args.baseline:
            bins = [args.baseline, args.binary]
            samples = [[], []]
            for i in range(runs + 1):
                for n in (1, 0) if i % 2 else (0, 1):
                    ms = sample(bins[n], group)
                    if i:
                        samples[n].append(ms)
            result = dict(case=group, median=list(map(statistics.median, samples)), samples=samples)
        else:
            times = [sample(args.binary, group) for _ in range(runs)]
            result = dict(case=group, median_ms=statistics.median(times), ms=times)
        print(json.dumps(result), flush=True)
