"""Prove byte-exact queue compatibility through real publication and conversion cuts."""

import argparse
import gzip
import json
import os
import signal
import sqlite3
import subprocess
from contextlib import closing
from pathlib import Path
from unittest.mock import patch

import test_watch_command as watches
from artifact_samples import sha
from control_delegation import read_items
from control_resilience import maintenance
from control_turnover import requests
from portable_upgrade import cut
from test_service_command import fixture


def blocked(binary, *args):
    result = subprocess.run([binary, "maintenance", *args], capture_output=True, timeout=10)
    assert result.returncode > 0, result.stdout[:250]


def pending(database):
    with closing(sqlite3.connect(database)) as db:
        (row,) = db.execute(
            "SELECT items,id,item_offset,item_total,attempt_count,attempt_at,"
            "raw_sha,publication_pin"
            " FROM native_outbox"
        )
        return row


def substitution(binary, database, state, encoded, original):
    replacement = original.replace(b"harbour", b"Harbour")
    assert replacement != original and len(original) == len(replacement)
    oversized = b"x" * ((2 << 20) + 1)
    for bad in (
        encoded[:17] + encoded[17:81] + gzip.compress(replacement),
        encoded + b" ",
        encoded[:-1],
        encoded.replace(b"/1\n", b"/9\n", 1),
        encoded[:17] + sha(oversized).encode() + gzip.compress(oversized),
    ):
        with closing(sqlite3.connect(database)) as db, db:
            db.execute("UPDATE native_outbox SET items=?", (bad,))
        blocked(binary, "audit", state)
        blocked(binary, "unpack-outbox", state)
    with closing(sqlite3.connect(database)) as db, db:
        db.execute("UPDATE native_outbox SET items=?", (encoded,))


def exercise(binary, previous, injected, point):
    with watches.bench() as b:
        recipe = b.watch("harbour")
        options = ["run", *b.options(), "--raw-store", recipe]
        with patch.dict(os.environ, GHIMERA_OUTBOX_STORAGE="gzip"):
            cut(injected, "after-deliver", *options)
        state = b.root / "state"
        db = state / "watch-state.sqlite3"
        encoded, *reservation = pending(db)
        assert encoded.startswith(b"ghimera.outbox/1\n")
        original = gzip.decompress(encoded[81:])
        assert sha(original).encode() == encoded[17:81] and reservation[3] == 1
        (item,) = json.loads(original)
        assert item["version"] == 1 and reservation[5] == item["watch"]["body_sha256"]
        (published,) = (b.root / "out").rglob("*.items.jsonl.gz")
        held = published.read_bytes()
        args = ("unpack-outbox", state)
        if point == "native":
            substitution(binary, db, state, encoded, original)
            assert maintenance(binary, "audit", state)["compressed_outbox_entries"] == 1
            watches.BINARY = binary
        else:
            watches.BINARY = previous
            review = maintenance(binary, *args)
            assert review["review"]["entries"] == 1
            token = review["review_digest"]
            blocked(binary, *args, "0" * 64, "--apply")
            cut(injected, point, "maintenance", *args, token, "--apply")
            plan = maintenance(binary, *args)
            count = plan["review"]["entries"]
            assert count == (1 if point.startswith("before-") else 0)
            if count:
                converted = maintenance(binary, *args, plan["review_digest"], "--apply")
                assert converted["records_verified"] and converted["applied"]
            assert maintenance(binary, *args)["review"]["entries"] == 0
            decoded, *after = pending(db)
            assert after == reservation and decoded.encode() == original
            maintenance(previous, "audit", state)
        b.call(*options)
        assert len(b.delivered()) == 1 and published.read_bytes() == held
        assert maintenance(binary, "audit", state)["pending_deliveries"] == 0
        print("verified", point)


def original_links(binary, injected, edge, storage):
    """Kill a real mission after both files have been linked, before the item file."""
    with fixture(injected) as f:
        f.settings()
        with (
            patch.dict(
                os.environ, GHIMERA_OUTBOX_STORAGE=storage, GHN_FAULT=edge + "-original-sync"
            ),
            f.running("--raw-store") as proc,
        ):
            job = f.mission("one")
            f.began("one")
            f.free("one")
            assert proc.wait(timeout=10) == -signal.SIGKILL
        state = f.root / "state"
        output = state / "missions" / job["id"]
        expected = {p.read_bytes() for p in (f.root / "bodies").glob("one-*")}
        raw = {p: p.read_bytes() for p in output.rglob("*.gz")}
        assert len(raw) == len(expected) == 2
        assert {gzip.decompress(body) for body in raw.values()} == expected
        with closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
            assert db.execute(
                "SELECT count(*),sum(attempt_count) FROM native_outbox"
            ).fetchone() == (2, 2)
        before = requests(f)
        f.binary = binary
        for _ in range(2):
            with f.running("--raw-store"):
                assert f.mission("one") == job
                f.reach(job, "completed")
            items = read_items(output)
            assert len(items) == 2
            assert {item["watch"]["body_sha256"] for item in items} == {sha(v) for v in expected}
            assert len(list(output.rglob("*.items.jsonl.gz"))) == 1
            assert all(path.read_bytes() == data for path, data in raw.items())
            assert maintenance(binary, "audit", state)["pending_deliveries"] == 0
        print("verified", edge, "original-sync", storage, "recovery requests", requests(f) - before)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("current", "previous", "injected"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("verification requires assertions")
    for point in ("native", "before-unpack", "after-unpack"):
        exercise(args.current, args.previous, args.injected, point)
    for edge in ("before", "after"):
        for storage in ("plain", "gzip"):
            original_links(args.current, args.injected, edge, storage)
