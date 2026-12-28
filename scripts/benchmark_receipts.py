"""Compare receipt storage at first commit through shutdown and independent readback."""

import argparse
import hashlib
import json
import os
import time
from pathlib import Path
from unittest.mock import patch

from benchmark_service import final_io, fixture, io, usage

from control_compaction import SPEC, contents, ledger, pages, receipts, watch_runs  # isort: skip
from control_resilience import fenced, maintenance  # isort: skip


def measure(binary: Path, storage: str):
    with fixture(str(binary)) as f:
        f.settings()
        f.free("one")
        start = time.monotonic()
        with (
            patch.dict(os.environ, GHIMERA_RECEIPT_STORAGE=storage),
            f.running("--raw-store") as process,
        ):
            watch, _ = watch_runs(f)
            plain = receipts(f, watch)
            assert all(row["state"] == "completed" and row["receipt"] for row in plain)
            assert sum(row["receipt"]["feed"]["written"] for row in plain) == SPEC["deliveries"]
            before = io(process)
            cpu, memory, _ = usage(process.pid)
            done = time.monotonic()
            route = "operations/" + watch["id"] + "/compact"
            counts, saved = pages(f, route)
            expected = SPEC["eligible"] if storage == "plain" else [0] * len(SPEC["pages"])
            assert counts == expected
            assert pages(f, route, True) == (counts, saved)
            assert pages(f, route) == ([0] * len(counts), 0)
            assert receipts(f, watch) == plain
            end = final_io(process)
        elapsed = time.monotonic() - start
        packed, size, requests = ledger(f, watch)
        assert packed == (SPEC["runs"] if storage == "gzip" else SPEC["compressed_receipts"])
        contents(f.root / "out")
        with fenced(f) as root:
            audit = maintenance(binary, "bundle", "audit", root)
            assert audit["checked_receipts"] == packed
            assert audit["checked_raw_links"] == SPEC["deliveries"]
        return dict(
            binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
            storage=storage,
            runs=len(plain),
            deliveries=SPEC["deliveries"],
            requests=requests,
            packed=packed,
            initial_run_bytes=size + saved,
            final_run_bytes=size,
            collection_seconds=done - start,
            through_exit_seconds=elapsed,
            collection_cpu=cpu,
            peak_rss_kib=memory,
            before_compaction=before,
            through_exit=end,
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--against", type=Path)
    parser.add_argument("--pairs", default=3, type=int)
    args = parser.parse_args()
    if not __debug__ or args.pairs < 1:
        parser.error("enable assertions and choose at least one pair")
    runs = [((args.against or args.binary).resolve(), "plain"), (args.binary.resolve(), "gzip")]
    for n in range(args.pairs):
        samples = [measure(path, mode) for path, mode in runs]
        assert samples[0]["requests"] == samples[1]["requests"]
        print(json.dumps(dict(pair=n + 1, samples=samples)), flush=True)
        runs.reverse()


if __name__ == "__main__":
    main()
