"""Prove byte-exact queue compatibility through real publication and conversion cuts."""

import argparse
import gzip
import json
import os
import sqlite3
import subprocess
from contextlib import closing
from pathlib import Path
from unittest.mock import patch

import test_watch_command as watches
from artifact_samples import sha
from control_resilience import maintenance
from portable_upgrade import cut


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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("current", "previous", "injected"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("verification requires assertions")
    for point in ("native", "before-unpack", "after-unpack"):
        exercise(args.current, args.previous, args.injected, point)
