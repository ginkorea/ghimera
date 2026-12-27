"""Verify references from retained and pending evidence before sealing an offline backup."""

import argparse
import contextlib
import gzip
import json
import os
import shutil
import signal
import sqlite3
import subprocess
import tempfile
from pathlib import Path
from unittest.mock import patch

from control_artifacts import idle
from control_delegation import read_items, research_fixture
from control_fixtures import request, wait_until
from control_resilience import fenced, maintenance

SPEC = json.loads((Path(__file__).parent / "fixtures/resilience-storage.json").read_bytes())


def watch_and_research(f):
    f.free("one")
    with f.running("--raw-store"):
        config = request(
            f.sock, "configurations", dict(id="live", mode="standing", recipe="one"), 201
        )
        watch = request(
            f.sock,
            "collections",
            dict(
                configuration_id="live",
                revision=config["revision"],
                idempotency_key="live",
                run_now=True,
            ),
            202,
        )
        idle(f, watch)
        rows = read_items(f.root / "out")
        assert sorted((r["url"], r["version"]) for r in rows) == sorted(
            zip(SPEC["live"]["urls"], SPEC["live"]["versions"], strict=True)
        )
        ids = []
        for name in ("Retired", "Retained"):
            job = f.http(
                "POST",
                "/runs",
                dict(intent=f"What happened at {name}?", languages=["en"]),
                status=202,
            )
            run = job["run_id"]
            wait_until(
                lambda run=run: f.http("GET", "/runs/" + run),
                lambda r: r["phase"] == "completed",
                timeout=30,
            )
            if name == "Retired":
                assert request(f.sock, "operations/research/retire", dict(run_id=run, apply=True))[
                    "retired"
                ]
            ids.append(run)
        return ids


def interrupt(f, instrumented):
    f.binary = instrumented
    with patch.dict(os.environ, GHN_FAULT="after-enqueue"), f.running("--raw-store") as proc:
        with contextlib.suppress(ConnectionError):
            f.mission("one", "interrupted")
        assert proc.wait(timeout=10) == -signal.SIGKILL


def corrupt(root, ids, name):
    retired, active = ids
    research = root / "research"
    output = research / (active + ".output")
    raw = next((root / "out").rglob(SPEC["live"]["first_sha256"] + ".*.gz"))
    journal = root / "runs" / active
    paths = {
        "missing_raw": raw,
        "missing_reservation": output / "reservation.json",
        "missing_ledger": journal / "ledger.jsonl",
        "missing_summary": journal / "summary.json",
        "missing_retired_manifest": research / (retired + ".retired"),
        "missing_receipt": output / "receipt.json",
        "missing_result": output / "result.json",
        "missing_request": research / (active + ".request"),
        "missing_retired_result": research / (retired + ".output") / "result.json",
    }
    if name in paths:
        paths[name].unlink()
    elif name == "changed_reservation":
        path = output / "reservation.json"
        path.write_bytes(path.read_bytes().replace(active.encode(), retired.encode()))
    elif name == "changed_checkpoint":
        path = journal / "checkpoint.json"
        path.write_bytes(bytes(path.stat().st_size))
    elif name == "incomplete_ledger":
        path = journal / "ledger.jsonl"
        path.write_bytes(path.read_bytes()[:-7])
    elif name == "substituted_raw":
        data = gzip.decompress(raw.read_bytes())
        raw.write_bytes(gzip.compress(bytes(len(data))))
    elif name == "broken_raw_link":
        raw.rename(raw.with_name("moved.gz"))
    elif name == "conflicting_manifest":
        shutil.copyfile(research / (retired + ".retired"), research / (retired + ".json"))
    elif name.startswith("changed") and name.endswith("request"):
        path = research / ((retired if name == "changed_retired_request" else active) + ".request")
        text = path.read_bytes()
        assert b"What" in text
        path.write_bytes(text.replace(b"What", b"When"))
    elif name.startswith("substituted_"):
        leaf = name.removeprefix("substituted_") + ".json"
        target = output / leaf
        previous = target.read_bytes()
        other = (research / (retired + ".output") / leaf).read_bytes()
        assert previous != other
        if leaf == "receipt.json":
            other = previous.replace(active.encode(), retired.encode())
        else:
            other = previous.replace(b"Retained", b"Replaced")
        assert previous != other and len(previous) == len(other)
        target.write_bytes(other)
    else:
        mutation = {
            "missing_outbox_body": "DELETE FROM native_outbox_raw",
            "changed_outbox_body": "UPDATE native_outbox_raw SET body=zeroblob(length(body))",
            "wrong_attempt_count": "UPDATE native_outbox SET attempt_count=99",
        }[name]
        with contextlib.closing(sqlite3.connect(root / "state/watch-state.sqlite3")) as db, db:
            assert db.execute(mutation).rowcount == 1


def pending(state):
    # Opening read-write may checkpoint the WAL on close, changing the witness.
    uri = (state / "watch-state.sqlite3").as_uri() + "?mode=ro"
    with contextlib.closing(sqlite3.connect(uri, uri=True)) as db:
        ((job,),) = db.execute(
            "SELECT id FROM native_control WHERE kind='collections' "
            "AND json_extract(value, '$.mode')='mission' "
            "AND json_extract(value, '$.active_run') IS NOT NULL"
        )
        ((items, digest, private),) = db.execute(
            "SELECT items,raw_sha,private_mission FROM native_outbox"
        )
        (row,) = json.loads(items)
        assert private and digest == SPEC["live"]["first_sha256"]
        assert row["url"] == SPEC["live"]["urls"][0] and row["version"] == 1
        return job, row


def restore_pending(binary, root, backup, digest):
    expected = pending(root / "state")
    destination = root.parent / "restored"
    args = ("bundle", "restore", backup, destination, digest, "--current", root)
    token = maintenance(binary, *args)["review_digest"]
    restored = maintenance(binary, *args, "--reconciled", token, "--apply")
    assert (
        restored["applied"]
        and restored["pending_deliveries"] == restored["checked_pending_originals"] == 1
    )
    assert pending(destination / "state") == expected
    root.rename(root.parent / "fenced")
    destination.rename(root)
    return *expected, restored["pending_deliveries"]


def qualify(binary, instrumented):
    with research_fixture(binary) as (f, server, _):
        ids = watch_and_research(f)
        standing = {r["url"]: r for r in read_items(f.root / "out")}
        interrupt(f, instrumented)
        server.shutdown()
        with fenced(f) as root, patch.dict(os.environ, {"PATH": os.environ["PATH"]}, clear=True):
            summary = maintenance(binary, "bundle", "audit", root)
            assert summary["pending_deliveries"] == SPEC["pending"]["mission_rows_before_failure"]
            assert summary["checked_originals"] == SPEC["live"]["delivered_originals"]
            assert summary["checked_raw_links"] == len(SPEC["live"]["urls"])
            accepted = []
            for case in SPEC["refuse_before_backup"]:
                with tempfile.TemporaryDirectory(dir=f.root) as work:
                    source = Path(work) / "damaged"
                    dest = Path(work) / "archived"
                    shutil.copytree(root, source)
                    corrupt(source, ids, case)
                    probe = subprocess.run(
                        [binary, "maintenance", "bundle", "backup", source, dest, "--apply"],
                        capture_output=True,
                        timeout=15,
                    )
                    assert probe.returncode >= 0
                    if not probe.returncode or dest.exists():
                        accepted.append(case)
            assert not accepted, accepted
            assert summary["checked_research_archives"] == SPEC["research"]["sealed"]
            assert summary["checked_pending_originals"] == 1
            backup = f.root / "sealed"
            good = maintenance(binary, "bundle", "backup", root, backup, "--apply")
            assert (
                maintenance(binary, "bundle", "verify", backup, good["sha256"])["sha256"]
                == good["sha256"]
            )
            job, queued, restored_pending = restore_pending(binary, root, backup, good["sha256"])
        f.binary = binary
        with f.running("--raw-store"):
            resumed = f.mission("one", "interrupted")
            assert resumed["id"] == job
            f.reach(resumed, "completed")
            f.items(resumed)
            live = read_items(f.root / "out")
            assert len(live) == SPEC["live"]["deliveries_after_recovery"]
            assert {r["url"]: r for r in live} == standing
            rows = read_items(f.root / "state/missions")
            assert len(rows) == SPEC["pending"]["mission_rows_after_recovery"]
            assert sorted(r["url"] for r in rows) == sorted(SPEC["live"]["urls"])
            (settled,) = [r for r in rows if r["item_id"] == queued["item_id"]]
            for field in ("version", "url", "title", "text", "provenance", "watch"):
                assert settled[field] == queued[field], field
            assert settled["provider_record"]["raw"]["sha256"] == SPEC["live"]["first_sha256"]
            for run in ids:
                assert f.http("GET", "/runs/" + run)["phase"] == "completed"
        with fenced(f) as root:
            checked = maintenance(binary, "bundle", "audit", root)
            assert checked["pending_deliveries"] == 0 and checked["checked_raw_links"] == 4
            assert checked["checked_research_archives"] == SPEC["research"]["sealed"]
            assert pending(f.root / "fenced/state") == (job, queued)
        print(
            json.dumps(
                dict(
                    rejected=len(SPEC["refuse_before_backup"]),
                    pending=summary["pending_deliveries"],
                    restored_pending=restored_pending,
                    recovered=len(rows),
                    sealed=checked["checked_research_archives"],
                    raw_links=checked["checked_raw_links"],
                )
            ),
            flush=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("instrumented", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires assertions")
    qualify(str(args.binary.resolve()), str(args.instrumented.resolve()))
