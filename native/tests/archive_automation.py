"""Automatic publication, archival and retirement with overlapping source references."""

import argparse
import json
import subprocess
import tempfile
import time
from pathlib import Path

from archive_retirement import audit
from archive_samples import TURN
from archive_trial import apply, expect, installation, options, stream_at
from archive_volume import policy as settings
from portable_trial import deliver, enable, policy, watch_grant, watches


def shared():
    archive = options("parquet-zstd", retire=dict(grants=[TURN["grant"]], min_age_seconds=0))
    with (
        tempfile.TemporaryDirectory() as folder,
        installation(folder, archive) as (b, watch, config, _),
    ):
        copies = [deliver(b, config, watch, f"notice-{i}", text) for i, text in enumerate("XYX")]
        assert len(set(copies)) == 3 and len(list((b.root / "out/external/raw").rglob("*.gz"))) == 2
        b.call("publish", "run", config)
        apply(b, config)
        command = ("publish", "retire", config, "news", 0)
        review = b.call(*command)[0]
        assert [e["shared_originals"] for e in review["entries"]] == [1, 0, 0], review
        assert review["bytes"] == sum(f.stat().st_size for f in (b.root / "out").rglob("*.gz"))
        b.call(*command, "--apply", review["review_sha256"])
        assert not list((b.root / "out").rglob("*.gz"))
        assert audit(b)["archive"]["retired"] == 3
        assert b.call("publish", "verify", stream_at(folder))[0]["records"] == 3


def shared_with_pending():
    with tempfile.TemporaryDirectory() as folder, watches.bench() as b:
        first, second = b.watch("harbour"), b.watch("inland")
        destinations = [
            dict(id=name, directory=folder, prefix="approved/") for name in ("news", "inland")
        ]
        grants = [watch_grant(b, first), watch_grant(b, second, "inland")]
        ids = [grant["id"] for grant in grants]
        archive = dict(
            encoding="parquet-zstd", grants=ids, retire=dict(grants=ids, min_age_seconds=0)
        )
        config = enable(b, policy(b.root, "a", destinations, grants, archive=archive))
        deliver(b, config, first, "first", "A")
        b.call("publish", "run", config)
        apply(b, config)
        command = ("publish", "retire", config, "news", 0)
        before = b.call(*command)[0]
        assert before["entries"][0]["shared_originals"] == 0

        # A new reference appears after review and must survive until its own confirmation.
        deliver(b, config, second, "later", "A")
        (raw,) = (b.root / "out/external/raw").rglob("*.gz")
        saved = raw.read_bytes()
        expect(b, "stale_review", *command[1:], "--apply", before["review_sha256"])
        revised = b.call(*command)[0]
        assert revised["entries"][0]["shared_originals"] == 1
        b.call(*command, "--apply", revised["review_sha256"])
        assert raw.read_bytes() == saved
        assert b.call("publish", "run", config)[0]["verified"] == 1
        for action in ("archive", "retire"):
            command = ("publish", action, config, "inland", 0)
            preview = b.call(*command)[0]
            assert b.call(*command, "--apply", preview["review_sha256"])[0]["applied"]
        assert not raw.exists() and audit(b)["archive"]["retired"] == 2
        for dest in ("news", "inland"):
            stream = stream_at(folder).parent / dest
            assert b.call("publish", "verify", stream)[0]["originals"] == 1


def packing_retry():
    archive = settings(False)
    archive["max_entries"] = 1
    with (
        tempfile.TemporaryDirectory() as folder,
        installation(folder, archive) as (b, watch, config, data),
    ):
        for number in range(2):
            deliver(b, config, watch, f"pack-{number}", str(number))
        assert b.call("publish", "run", config)[0]["verified"] == 2
        stream = stream_at(folder)
        first = min(
            (json.loads(f.read_bytes()) for f in (stream / "complete").iterdir()),
            key=lambda entry: entry["sequence"],
        )
        primary = stream / first["objects"][0]["key"]
        saved = primary.read_bytes()
        primary.write_bytes(b"x" * len(saved))
        archive["automatic"] = True
        enable(b, data)
        assert b.call("publish", "run", config, code=1)[0]["maintenance"]["errors"] == 1
        assert b.call("publish", "run", config)[0]["maintenance"]["records"] == 1
        receipts = b.call("publish", "archive-receipts", config, "news", 0)[0]["batches"]
        assert [row["first"] for row in receipts] == [2]
        primary.write_bytes(saved)
        report = b.call("publish", "run", config)[0]
        assert (
            report["maintenance"]["records"] == 1 and not report["publication"]["archive"]["issues"]
        )
        assert audit(b)["archive"]["batches"] == 2 and len(b.delivered()) == 2
        assert b.call("publish", "verify", stream)[0]["records"] == 2


def repaired_batch(later):
    archive = settings(True)
    archive["max_entries"] = 3
    archive["retire"]["automatic"] = False
    with (
        tempfile.TemporaryDirectory() as folder,
        installation(folder, archive) as (b, watch, config, data),
    ):
        stream = stream_at(folder)
        run = ("publish", "run", config)
        for number in range(3):
            deliver(b, config, watch, f"batch-{number}", str(number))
        assert b.call(*run)[0]["verified"] == 3
        (first,) = (stream / "archive/v1/tables").iterdir()
        if later:
            deliver(b, config, watch, "later", "3")
            assert b.call(*run)[0]["verified"] == 1
        saved = first.read_bytes()
        first.write_bytes(b"x" * len(saved))
        archive["retire"]["automatic"] = True
        enable(b, data)
        blocked = b.call(*run, code=1)[0]["publication"]["archive"]
        assert blocked["issues"][0]["reason"] == "archive_table_mismatch"
        assert blocked["retired"] == 0
        if later:
            assert b.call(*run)[0]["maintenance"]["removed"] == 1
        assert sorted(row["version"] for row in b.delivered()) == [1, 2, 3]
        first.write_bytes(saved)
        result = b.call(*run)[0]
        assert result["verified"] == 0 and result["maintenance"]["removed"] == 3
        assert not result["publication"]["archive"]["issues"]
        assert not list((b.root / "out").rglob("*.gz"))
        assert b.call(*run)[0]["maintenance"]["removed"] == 0
        assert b.call("publish", "verify", stream)[0]["records"] == 3 + int(later)


def repeated_passes(damaged):
    archive = settings(True)
    archive["max_entries"] = 1
    archive["retire"]["automatic"] = False
    with (
        tempfile.TemporaryDirectory() as folder,
        installation(folder, archive) as (b, watch, config, data),
    ):
        copies = [deliver(b, config, watch, f"pass-{i}", text) for i, text in enumerate("ABC")]
        tables = {}
        originals = {}
        stream = stream_at(folder)
        for submission in range(3):
            result = b.call("publish", "run", config)[0]
            assert result["verified"] == (3 if not submission else 0)
            (table,) = set((stream / "archive/v1/tables").iterdir()) - tables.keys()
            tables[table] = table.read_bytes()
        assert audit(b)["archive"]["retired"] == 0
        archive["retire"]["automatic"] = True
        if damaged:
            originals = dict(list(tables.items())[:2])
            for table, payload in originals.items():
                table.write_bytes(b"x" * len(payload))
        else:
            archive["retire"]["holds"] = copies[:2]
        enable(b, data)
        if damaged:
            for _ in originals:
                failed = b.call("publish", "run", config, code=1)[0]
                assert failed["maintenance"]["errors"] == 1
                assert len(b.delivered()) == 3
            copies.append(deliver(b, config, watch, "late", "D"))
        result = b.call("publish", "run", config)[0]
        assert result["verified"] == int(damaged)
        assert result["maintenance"]["removed"] == 1, result
        info = result["publication"]["archive"]
        assert info["retired"] == 1 and info["issues"][0]["sequence"] == 1
        assert info["issues"][0]["reason"] == ("archive_table_mismatch" if damaged else "held")
        retained = [1, 2, 4] if damaged else [1, 2]
        assert sorted(row["version"] for row in b.delivered()) == retained
        for table, payload in originals.items():
            table.write_bytes(payload)
        archive["retire"].pop("holds", None)
        enable(b, data)
        for i in range(len(retained)):
            result = b.call("publish", "run", config)[0]
            assert result["verified"] == 0 and result["maintenance"]["removed"] == 1
            assert sorted(row["version"] for row in b.delivered()) == retained[i + 1 :]
        final = audit(b)["archive"]
        assert final["retired"] == final["batches"] == len(copies) and not final["issues"]
        assert not list((b.root / "out").rglob("*.gz"))
        assert b.call("publish", "verify", stream)[0]["records"] == len(copies)


def writes(pid):
    return {
        k: int(v)
        for line in Path(f"/proc/{pid}/io").read_text().splitlines()
        for k, v in [line.split(": ")]
        if k in ("wchar", "write_bytes")
    }


def serve():
    with tempfile.TemporaryDirectory() as folder, watches.bench() as b:
        first = b.watch("harbour")
        second = b.watch("harbour-2")
        targets = [dict(id=k, directory=folder) for k in ("news", "local")]
        grants = [watch_grant(b, first), watch_grant(b, second, "local")]
        archive = settings(True)
        archive["grants"].append("local-standing")
        archive["retire"]["grants"].append("local-standing")
        data = policy(
            b.root, "a", targets, grants, archive=archive, poll_seconds=1, wake_on_write=True
        )
        config = enable(b, data)
        held = deliver(b, config, first, "first", "A")
        archive["retire"]["holds"] = [held]
        enable(b, data)
        deliver(b, config, second, "second", "A")
        assert len(list((b.root / "out/external/raw").rglob("*.gz"))) == 1
        child = subprocess.Popen(
            [watches.BINARY, "publish", "serve", config], stdout=subprocess.PIPE
        )

        def drained(total):
            end = time.monotonic() + 15
            while time.monotonic() < end:
                assert child.poll() is None
                status = b.call("publish", "status", config)[0]["publication"]
                info = status["archive"]
                if info["retired"] == total - 1 and info["issues"]:
                    assert info["issues"][0]["reason"] == "held"
                    assert info["issues"][0]["sequence"] == 1
                    assert info["deliveries"] == total and status["queues_empty"]
                    return
                time.sleep(0.1)
            raise AssertionError(status)

        try:
            drained(2)
            deliver(b, config, first, "third", "B")
            drained(3)
            assert len(list((b.root / "out/external/raw").rglob("*.gz"))) == len(b.delivered()) == 1
            time.sleep(0.25)
            before = writes(child.pid)
            time.sleep(2.3)
            assert before == writes(child.pid), (before, writes(child.pid))
        finally:
            child.terminate()
            result, _ = child.communicate(timeout=10)
            assert child.returncode == 0
        done = json.loads(result)
        assert done["maintenance"]["removed"] == 2 and done["verified"] == 3
        assert audit(b)["archive"]["retired"] == 2
        del archive["retire"]["holds"]
        enable(b, data)
        final = b.call("publish", "run", config)[0]["publication"]["archive"]
        assert not final["issues"] and final["retired"] == 3
        assert not list((b.root / "out").rglob("*.gz"))
        assert audit(b)["archive"]["retired"] == 3


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    watches.BINARY = parser.parse_args().binary.resolve()
    shared()
    shared_with_pending()
    packing_retry()
    repaired_batch(False)
    repaired_batch(True)
    repeated_passes(False)
    repeated_passes(True)
    serve()
