"""Crash on either side of receipt compaction and replay the original action keys."""

import argparse
import contextlib
import hashlib
import json
import os
import signal
import sqlite3
from pathlib import Path
from unittest.mock import patch

from control_artifacts import idle
from control_delegation import read_items
from control_fixtures import request
from control_resilience import fenced, maintenance, refused, rollback_readers
from test_service_command import fixture

SPEC = json.loads((Path(__file__).parent / "fixtures/resilience-history.json").read_bytes())


def watch_runs(f):
    config = request(f.sock, "configurations", dict(id="live", mode="standing", recipe="one"), 201)
    body = dict(
        configuration_id="live", revision=config["revision"], idempotency_key="start", run_now=True
    )
    for n in range(1, SPEC["runs"] + 1):
        title = SPEC["versions"]["title"].format(number=n)
        (f.root / "bodies/one-plain").write_text(
            f"<article><h1>{title}</h1><p>Evidence {n}.</p></article>"
        )
        if n == 1:
            watch = request(f.sock, "collections", body, 202)
        else:
            f.act(watch, "run_now", key=f"edit-{n}")
        assert idle(f, watch)["run_count"] == n
    return watch, body


def receipts(f, watch):
    return [
        request(f.sock, f"collections/{watch['id']}/runs/{n:016d}")
        for n in range(1, SPEC["runs"] + 1)
    ]


def contents(directory):
    items = read_items(directory)
    changes = SPEC["versions"]
    assert len(items) == SPEC["deliveries"]
    assert [(row["url"], row["version"]) for row in items if row["url"] != changes["url"]] == [
        (SPEC["unchanged_url"], 1)
    ]
    assert sorted(
        (row["version"], row["title"]) for row in items if row["url"] == changes["url"]
    ) == [
        (n, changes["title"].format(number=n)) for n in range(changes["first"], changes["last"] + 1)
    ]
    return digests(directory)


def digests(directory):
    return {
        str(p.relative_to(directory)): hashlib.sha256(p.read_bytes()).hexdigest()
        for p in directory.rglob("*")
        if p.is_file()
    }


def ledger(f, watch, expected=SPEC["runs"]):
    with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        rows, packed, size = db.execute(
            "SELECT count(*), sum(json_type(value,'$.receipt_gzip') IS NOT NULL),"
            " sum(length(CAST(value AS blob)))"
            " FROM native_control WHERE kind=?",
            ("runs:" + watch["id"],),
        ).fetchone()
        assert rows == expected
        return packed, size, db.execute("SELECT count(*) FROM requests").fetchone()[0]


def pages(f, route, apply=False):
    after = ""
    results = []
    while True:
        row = request(f.sock, route, dict(keep=SPEC["keep"], after=after, apply=apply))
        assert row["apply"] is apply and row["last"] > after
        results.append(row)
        if "next" not in row:
            break
        assert row["last"] == row["next"]
        after = row["next"]
    assert [r["scanned"] for r in results] == SPEC["pages"]
    return [r["eligible"] for r in results], sum(r["bytes_saved"] for r in results)


def trial(binary, injected, previous, point):
    with fixture(binary) as f:
        f.settings()
        f.free("one")
        with f.running("--raw-store"):
            watch, body = watch_runs(f)
            before = receipts(f, watch)
            files = contents(f.root / "out")
            route = "operations/" + watch["id"] + "/compact"
            request(f.sock, route, dict(keep=0, apply=True), 400)
            estimate, saving = pages(f, route)
            assert estimate == SPEC["eligible"] and saving > 0
        count, size, calls = ledger(f, watch)
        assert count == 0
        f.binary = injected
        with patch.dict(os.environ, GHN_FAULT=point), f.running("--raw-store") as proc:
            with contextlib.suppress(ConnectionError):
                f.http("POST", "/v1/" + route, dict(keep=SPEC["keep"], apply=True))
            assert proc.wait(timeout=10) == -signal.SIGKILL
        count, _, _ = ledger(f, watch)
        assert count == SPEC["post_interrupt"][point]
        f.binary = binary
        with f.running("--raw-store"):
            assert receipts(f, watch) == before
            remaining = pages(f, route)
            assert sum(remaining[0]) == SPEC["compressed_receipts"] - count
            assert pages(f, route, True) == remaining
            assert pages(f, route, True) == ([0] * len(estimate), 0)
        rollback_readers(binary, f.root / "state")
        for executable in (previous, binary):
            f.binary = executable
            with f.running("--raw-store"):
                assert request(f.sock, "collections", body, 202)["id"] == watch["id"]
                for n in range(2, SPEC["runs"] + 1):
                    f.act(watch, "run_now", key=f"edit-{n}")
                assert idle(f, watch)["run_count"] == SPEC["runs"]
                assert receipts(f, watch) == before
            assert ledger(f, watch) == (SPEC["compressed_receipts"], size - saving, calls)
            assert contents(f.root / "out") == files
        with fenced(f) as root:
            backup = f.root / "backup"
            dest = f.root / "relocated"
            snapshot = maintenance(binary, "bundle", "backup", root, backup, "--apply")
            restore = ("bundle", "restore", backup, dest, snapshot["sha256"], "--current", root)
            digest = maintenance(binary, *restore)["review_digest"]
            maintenance(binary, *restore, "--reconciled", digest, "--apply")
            audit = maintenance(binary, "bundle", "audit", dest)
            assert contents(dest / "out") == files
            assert audit["checked_receipts"] == SPEC["compressed_receipts"]
            assert audit["checked_raw_links"] == SPEC["deliveries"]
            print(
                json.dumps(
                    dict(
                        point=point,
                        runs=SPEC["runs"],
                        committed_at_crash=count,
                        receipts=audit["checked_receipts"],
                        deliveries=audit["checked_raw_links"],
                        bytes_before=size,
                        bytes_saved=saving,
                        unchanged_requests=calls,
                    )
                ),
                flush=True,
            )


def standing_receipts(binary, previous):
    """Verify first-commit packing without a compaction pass, even across rollback."""
    with fixture(binary) as f:
        f.settings()
        f.free("one")
        with patch.dict(os.environ, GHIMERA_RECEIPT_STORAGE="gzip"), f.running("--raw-store"):
            watch, body = watch_runs(f)
            before = receipts(f, watch)
            files = contents(f.root / "out")
        stored = ledger(f, watch)
        assert stored[0] == SPEC["runs"]
        rollback_readers(binary, f.root / "state")
        for executable in (previous, binary):
            f.binary = executable
            with f.running("--raw-store"):
                assert request(f.sock, "collections", body, 202)["id"] == watch["id"]
                assert receipts(f, watch) == before
            assert ledger(f, watch) == stored
            assert contents(f.root / "out") == files
        with fenced(f) as root:
            audit = maintenance(binary, "bundle", "audit", root)
            assert audit["checked_receipts"] == stored[0]
            assert audit["checked_raw_links"] == SPEC["deliveries"]
            with contextlib.closing(sqlite3.connect(root / "state/watch-state.sqlite3")) as db:
                with db:
                    changed = db.execute(
                        "UPDATE native_control SET value=json_set(value,'$.receipt_sha256',?)"
                        " WHERE kind=? AND id=?",
                        ("0" * 64, "runs:" + watch["id"], f"{1:016d}"),
                    )
                    assert changed.rowcount == 1
            refused(binary, "audit", root)
        print(json.dumps(dict(standing_on_commit=stored[0], verified_restarts=2)), flush=True)


def private_receipt(binary, previous):
    with fixture(binary) as f:
        f.settings()
        f.free("one")
        with f.running():
            job = f.mission("one")
            f.reach(job, "completed")
            receipt = f.items(job)
            files = digests(f.root / "state/missions")
            assert len(read_items(f.root / "state/missions")) == 2
            assert ledger(f, job, expected=1)[0] == 1
        rollback_readers(binary, f.root / "state")
        for f.binary in previous, binary:
            with f.running():
                assert f.mission("one") == job
                assert f.items(job) == receipt
                assert digests(f.root / "state/missions") == files
        print(json.dumps(dict(compressed_on_commit=1, verified_restarts=2)), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("instrumented")
    parser.add_argument("previous")
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    private_receipt(args.binary, args.previous)
    standing_receipts(args.binary, args.previous)
    with patch.dict(os.environ, GHIMERA_RECEIPT_STORAGE="plain"):
        for point in SPEC["post_interrupt"]:
            trial(args.binary, args.instrumented, args.previous, point)
