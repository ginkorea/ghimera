"""Check the producer's independent proof before and after removing eligible files."""

import argparse
import fcntl
import json
import os
import sqlite3
import tempfile
from contextlib import closing, contextmanager
from pathlib import Path

from archive_samples import TURN
from archive_trial import apply, expect, installation, offline, options, stream_at
from archive_volume import volume
from control_resilience import fenced, maintenance, refused
from portable_recovery import bundle, deny, seal, use_copy
from portable_trial import deliver, enable, watches, write_policy


def setting(**limits):
    return dict(grants=[TURN["grant"]], min_age_seconds=0, **limits)


@contextmanager
def producer(encoding="parquet-zstd", **limits):
    with tempfile.TemporaryDirectory() as folder:
        stream = stream_at(folder)
        archive = options(encoding, retire=setting(), **limits)
        with installation(folder, archive) as (b, watch, config, data):
            delivery = deliver(b, config, watch, "a1", "X")
            args = ("publish", "retire", config, "news", 0)
            assert not b.call(*args)[0]["eligible"]
            b.call("publish", "run", config)
            assert not b.call(*args)[0]["eligible"]
            m = json.loads(next((stream / "complete").iterdir()).read_bytes())
            assert m["delivery_id"] == delivery
            paths = [b.root / "out" / part["name"] for part in m["objects"]]
            yield b, watch, data, args, stream, delivery, paths


def audit(b):
    with fenced(b) as root:
        return maintenance(watches.BINARY, "bundle", "audit", root)


def retired(b, args, stream, paths, delivery, archived):
    assert not any(path.exists() for path in paths)
    assert b.call(*args)[0]["eligible"] == 0
    assert audit(b)["archive"]["retired"] == 1
    config = args[2]
    before = {p: p.stat().st_mtime_ns for p in stream.rglob("*") if p.is_file()}
    b.call("publish", "reconcile", config, delivery)
    (drained,) = b.call("publish", "run", config)
    assert drained["verified"] == drained["unresolved"] == 0
    assert b.call("publish", "archive", config, "news", 0)[0]["rows"] == 0
    assert before == {p: p.stat().st_mtime_ns for p in stream.rglob("*") if p.is_file()}
    offline(b, stream, archived, 1)


def watch():
    with producer() as (b, _, data, args, stream, delivery, paths):
        config = args[2]
        archived = apply(b, config)
        (plan,) = b.call(*args)
        assert plan["eligible"] == 1 and plan["bytes"] == sum(p.stat().st_size for p in paths)
        assert plan["allocated_bytes"] == sum(p.stat().st_blocks * 512 for p in paths)
        assert not plan["applied"] and plan["entries"][0]["delivery_id"] == delivery
        token = plan["review_sha256"]
        command = (*args[1:], "--apply", token)
        expect(b, "stale_review", *args[1:], "--apply", "0" * 64)
        fd = os.open(b.root / "out", os.O_DIRECTORY)
        try:
            fcntl.flock(fd, fcntl.LOCK_SH)
            expect(b, "publication_busy", *command)
        finally:
            os.close(fd)
        table = next((stream / "archive/v1/tables").iterdir())
        payload = table.read_bytes()
        table.write_bytes(b"x" * len(payload))
        expect(b, "archive_table_mismatch", *command)
        table.write_bytes(payload)
        remote = json.loads(next((stream / "complete").iterdir()).read_bytes())
        obj = stream / remote["objects"][1]["key"]
        wire = obj.read_bytes()
        obj.write_bytes(b"x" * len(wire))
        expect(b, "recipient_conflict", *command)
        obj.write_bytes(wire)
        write_policy(config, dict(data, grants=[], archive=None))
        expect(b, "invalid_publication", *command)
        write_policy(config, data)
        assert audit(b)["archive"]["retired"] == 0
        link = b.root / "hold"
        link.hardlink_to(paths[0])
        assert b.call(*args)[0]["entries"][0]["reason"] == "shared_copy"
        link.unlink()
        expect(b, "stale_review", *command)
        for limit, reason in (
            (dict(min_age_seconds=300), "retention_period"),
            (dict(holds=[delivery]), "held"),
        ):
            archive = dict(data["archive"], retire=dict(setting(), **limit))
            enable(b, dict(data, archive=archive))
            assert b.call(*args)[0]["entries"][0]["reason"] == reason
            expect(b, "stale_review", *command)
        enable(b, data)
        assert all(p.is_file() for p in paths)
        review = b.call(*args)[0]
        (done,) = b.call(*args, "--apply", review["review_sha256"])
        assert done == dict(review, applied=True)
        retired(b, args, stream, paths, delivery, archived)
        with closing(sqlite3.connect(b.root / "state/watch-state.sqlite3")) as db:
            db.execute(
                "UPDATE publication_queue SET retirement=? WHERE delivery=?", ("f" * 64, delivery)
            )
            db.commit()
        with fenced(b) as root:
            refused(watches.BINARY, "audit", root)


def restore_writer(operation):
    with producer() as (b, watch, data, args, stream, delivery, paths):
        data = dict(data, volumes=[volume()])
        config = enable(b, data)
        archived = apply(b, config)
        (plan,) = b.call(*args)
        assert b.call(*args, "--apply", plan["review_sha256"])[0]["applied"]
        baseline = audit(b)
        status = baseline["archive"]
        assert status["retired"] == 1
        snapshot, vault, dest = (b.root / name for name in ("snapshot", "escrow", "new"))
        with fenced(b) as root:
            saved = bundle(operation, root, snapshot, "--apply")
            assert saved["publication"]["archive"] == status
            tree = saved["sha256"]
            packed = operation == "archive"
            extra = ["--archive", saved["archive"]["sha256"]] if packed else []
            assert bundle("verify", snapshot, tree, *extra)["sha256"] == tree
            token = seal(root, vault)
            restore = ("restore", snapshot, dest, tree, *extra, "--witness", vault, token)
            review = bundle(*restore)["review_digest"]
            done = bundle(*restore, "--reconciled", review, "--apply")
            assert done["applied"] and done["witness"]["state"] == "consumed"
            assert done["publication"]["archive"] == status
            assert done["publication_checkpoints"] == baseline["publication_checkpoints"]
            if packed:
                assert done["archive"]["schema"] == "ghimera.private-archive/1"
                assert done["archive"]["sha256"] == saved["archive"]["sha256"]
            deny("restore", snapshot, b.root / "other", *restore[3:])
            assert bundle("audit", dest)["sha256"] == tree
        use_copy(b, dest)
        expect(b, "approval_changed", "check", config)
        enable(b, data)
        (receipt,) = b.call(
            "run",
            *b.options(),
            "--publication",
            config,
            "--raw-store",
            "--native-only",
            "--run-id",
            "replay",
            watch,
        )
        assert not receipt["feed"]["written"]
        retired(b, args, stream, paths, delivery, archived)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    watches.BINARY = parser.parse_args().binary.resolve()
    watch()
    restore_writer("backup")
    restore_writer("archive")
