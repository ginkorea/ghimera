"""Exercise the installed collector's page reuse, incremental and full reclamation paths."""

import argparse
import contextlib
import json
import os
import sqlite3
import subprocess
import tempfile
import time
from pathlib import Path

import test_watch_command as watches
from control_compaction import SPEC, contents, ledger, pages, receipts, watch_runs
from control_fixtures import request
from control_resilience import fenced, maintenance, refused
from portable_retention import setup
from portable_upgrade import cut
from test_service_command import fixture

CUTS = ("vacuum", "incremental", "vacuum-sync")
LIMIT = str(64 << 20)


def measured(binary, args):
    begin = time.perf_counter()
    with tempfile.TemporaryFile() as output, tempfile.TemporaryFile() as error:
        with subprocess.Popen([binary, "maintenance", *args], stdout=output, stderr=error) as proc:
            os.waitid(os.P_PID, proc.pid, os.WEXITED | os.WNOWAIT)
            io = (Path("/proc") / str(proc.pid) / "io").read_text().splitlines()
            counts = dict(line.split(": ") for line in io)
            status = proc.wait()
        seconds = time.perf_counter() - begin
        error.seek(0)
        assert not status, (status, error.read(240))
        output.seek(0)
        return json.load(output), dict(
            elapsed=seconds,
            logical=int(counts["wchar"]),
            accounted=int(counts["write_bytes"]),
            cancelled=int(counts["cancelled_write_bytes"]),
        )


def reclaim(binary, root, method, limit=LIMIT, injected=None, point=None):
    base = ("bundle", "compact", root)
    args = (*base, method, "512", limit)
    review = maintenance(binary, *args)
    assert review["eligible"] and not review["applied"], review
    assert review["review"]["estimated_write_bytes"] <= int(limit)
    check = review["review"]["records_sha256"]
    initial = review["review"]["before"]
    result = dict(method=method, point=point, before=initial, passes=[])
    if point:
        cut(injected, point, "maintenance", *args, review["review_digest"], "--apply")
        review = maintenance(binary, *args)
    while review["eligible"]:
        assert len(result["passes"]) < 8
        previous = review["review"]["before"]
        assert review["review"]["records_sha256"] == check
        saved, io = measured(binary, (*args, review["review_digest"], "--apply"))
        assert saved["records_verified"] and saved["applied"]
        assert saved["after"]["reusable_pages"] < previous["reusable_pages"]
        assert saved["after"]["incremental_supported"] == previous["incremental_supported"]
        assert saved["verified"]["database"] == "ok"
        result["passes"].append(
            dict(
                **io,
                release=saved["database_bytes_released"],
                allocated=saved["database_allocated_bytes_released"],
                wal=saved["wal_allocated_bytes_released"],
            )
        )
        review = maintenance(binary, *args)
        assert saved["after_sha256"] == review["sha256"]
    assert review["reason"] == "below_minimum"
    assert review["review"]["records_sha256"] == check
    assert review["review"]["before"]["reusable_pages"] == 0
    result["after"] = review["review"]["before"]
    return result


def churn(db, size):
    db.execute("CREATE TABLE disposable(data BLOB)")
    db.execute("INSERT INTO disposable VALUES(randomblob(?))", (size,))
    db.execute("DROP TABLE disposable")
    db.commit()


def trial(binary, method, injected=None, point=None):
    watches.BINARY = binary
    with watches.bench() as b:
        _, args, stream, export, original, remote = setup(b)
        local_copy = export.read_bytes()
        source = original.read_bytes()
        with fenced(b) as root:
            database = root / "state/watch-state.sqlite3"
            base = ("bundle", "compact", root)
            with contextlib.closing(sqlite3.connect(database)) as db:
                if method == "incremental":
                    # Prepare a database already supporting incremental vacuum.
                    db.execute("PRAGMA auto_vacuum=incremental")
                    db.execute("VACUUM")
                churn(db, 512000)
                first = database.stat().st_size
                churn(db, 256000)
                assert database.stat().st_size == first
            if not point:
                reuse = maintenance(binary, *base, "reuse", "512", LIMIT)
                assert reuse["reason"] == "keep_for_reuse"
                assert reuse["review"]["before"]["reusable_bytes"] >= 512000
                small = maintenance(binary, *base, method, "512", "1")
                assert small["reason"] == "rewrite_budget"
                refused(
                    binary, "compact", root, method, "512", "1", small["review_digest"], "--apply"
                )
                if method == "full":
                    disabled = maintenance(binary, *base, "incremental", "512", LIMIT)
                    assert disabled["reason"] == "incremental_not_enabled"
                over = maintenance(binary, *base, method, LIMIT, LIMIT)
                assert over["reason"] == "below_minimum"
                change = (*base, method, "512", LIMIT)
                review = maintenance(binary, *change)
                (root / "authority/extra").write_text("new record")
                refused(binary, *change[1:], review["review_digest"], "--apply")
                with contextlib.closing(sqlite3.connect(database)) as db:
                    db.execute("BEGIN")
                    db.execute("SELECT count(*) FROM publication_queue").fetchone()
                    busy = maintenance(binary, *change)
                    refused(binary, *change[1:], busy["review_digest"], "--apply")
            result = reclaim(
                binary,
                root,
                method,
                str(3 << 20) if method == "incremental" else LIMIT,
                injected,
                point,
            )
            if method == "incremental" and not point:
                assert len(result["passes"]) >= 2
            proof = maintenance(binary, "bundle", "audit", root)
            assert proof["publication"]["verified"] == 1
        assert (
            original.read_bytes() == source
            and export.read_bytes() == remote.read_bytes() == local_copy
        )
        (status,) = b.call("publish", "run", args[2])
        assert not status["verified"] and not status["unresolved"]
        (verified,) = b.call("publish", "verify", stream)
        assert verified["deliveries"] == verified["records"] == 1
        return result


def receipt_trial(binary, method):
    with fixture(binary) as f:
        f.settings()
        f.free("one")
        if method == "incremental":
            (f.root / "state").mkdir(mode=0o700, exist_ok=True)
            with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
                db.execute("PRAGMA page_size=512")
                db.execute("PRAGMA auto_vacuum=incremental")
                db.execute("VACUUM")
        with f.running("--raw-store"):
            watch, body = watch_runs(f)
            originals = contents(f.root / "out")
            before = receipts(f, watch)
            route = "operations/" + watch["id"] + "/compact"
            count, size, calls = ledger(f, watch)
            assert not count
            review = pages(f, route)
            assert pages(f, route, True) == review and sum(review[0]) == SPEC["compressed_receipts"]
        with fenced(f) as root:
            result = reclaim(binary, root, method)
        with f.running("--raw-store"):
            assert request(f.sock, "collections", body, 202)["id"] == watch["id"]
            for n in range(2, SPEC["runs"] + 1):
                f.act(watch, "run_now", key=f"edit-{n}")
            assert receipts(f, watch) == before
        assert contents(f.root / "out") == originals
        assert ledger(f, watch) == (SPEC["compressed_receipts"], size - review[1], calls)
        return dict(
            **result,
            row_bytes_saved=review[1],
            keys=len(before),
            requests=calls,
            receipts=SPEC["compressed_receipts"],
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("injected", nargs="?")
    parser.add_argument("--receipts", action="store_true")
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    for mode in ("full", "incremental"):
        print(json.dumps(trial(args.binary, mode)), flush=True)
        if args.receipts:
            print(json.dumps(receipt_trial(args.binary, mode)), flush=True)
    if args.injected:
        for event in CUTS:
            for edge in ("before-", "after-"):
                mode = "incremental" if event == "incremental" else "full"
                print(json.dumps(trial(args.binary, mode, args.injected, edge + event)), flush=True)
