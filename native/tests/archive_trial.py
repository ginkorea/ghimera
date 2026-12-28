"""Production archival from a real publication queue, including offline restoration."""

import argparse
import contextlib
import json
import tempfile
from pathlib import Path

from archive_samples import ARCHIVE, TURN, inventory
from portable_trial import (
    deliver,
    digest,
    enable,
    objects,
    policy,
    watch_grant,
    watches,
    write_policy,
)


def options(encoding, source="recipient", **limits):
    return dict(encoding=encoding, input=source, grants=[TURN["grant"]], **limits)


@contextlib.contextmanager
def installation(directory, archive):
    with watches.bench() as b:
        watch = b.watch(TURN["watch"], extra="[sites.extraction]\nmin_body_chars=1")
        config = policy(
            b.root,
            "a",
            [dict(id="news", directory=str(directory), prefix="approved/")],
            [watch_grant(b, watch)],
            archive=archive,
        )
        yield b, watch, enable(b, config), config


def stream_at(folder):
    return Path(folder) / "approved/portable/v1/a/news"


def expect(b, reason, *args):
    (error,) = b.call("publish", *args, code=1)
    assert error == {"ok": False, "reason": reason}, error


def apply(b, config, after=0):
    args = ("publish", "archive", config, "news", after)
    (review,) = b.call(*args)
    assert not review["applied"] and review["rows"] > 0, review
    (report,) = b.call(*args, "--apply", review["review_sha256"])
    assert report == dict(review, applied=True)
    return report


def offline(b, stream, archived, rows):
    sha = archived["archive_sha256"]
    command = ("archive-verify", stream, sha)
    (result,) = b.call("publish", *command)
    assert result["records"] == result["originals"] == rows
    assert result["archive_sha256"] == sha and result["encoding"] == archived["encoding"]
    with tempfile.TemporaryDirectory() as folder:
        restored = Path(folder) / "a/news"
        restored.parent.mkdir(mode=0o700)
        for _ in range(2):
            (readback,) = b.call("publish", *command, "--restore", restored)
            assert readback == dict(result, restored=True)
        (report,) = b.call("publish", "verify", restored)
        assert report["records"] == rows
        for seq in range(1, rows + 1):
            source = stream / f"complete/{seq:020d}.json"
            wire = (restored / f"complete/{seq:020d}.json").read_bytes()
            assert wire == source.read_bytes()
            m = json.loads(wire)
            assert objects(restored, m) == objects(stream, m)
        for part in m["objects"]:
            member = stream / part["key"]
            original = member.read_bytes()
            member.write_bytes(b"!" * len(original))
            expect(b, "archive_source_mismatch", *command, "--restore", restored)
            member.write_bytes(original)
        # Reconstruct a missing legacy gzip from the sealed rows in a fresh directory.
        original_key = stream / m["objects"][0]["key"]
        gzip_bytes = original_key.read_bytes()
        original_key.unlink()
        (restored / m["objects"][0]["key"]).unlink()
        b.call("publish", *command, "--restore", restored)
        assert (restored / m["objects"][0]["key"]).read_bytes() == gzip_bytes
        original_key.write_bytes(gzip_bytes)
    return result


def smoke(encoding, source, sample=None):
    with tempfile.TemporaryDirectory() as folder:
        stream = stream_at(folder)
        with installation(folder, options(encoding, source)) as (b, watch, config, data):
            ids = [deliver(b, config, watch, f"watch-{i}", i) for i in range(1, 4)]
            assert len(set(ids)) == 3
            args = ("publish", "archive", config, "news", 0)
            assert b.call(*args)[0]["rows"] == 0
            b.call("publish", "run", config)
            assert b.call(*args)[0]["rows"] == 3 and not (stream / "archive").exists()
            expect(b, "stale_review", *args[1:], "--apply", "0" * 64)
            assert not (stream / "archive").exists()
            result = apply(b, config)
            assert result["rows"] == 3 and result["first"] == 1 and result["through"] == 3
            assert b.call(*args)[0]["rows"] == 0
            (receipt,) = b.call("publish", "archive-receipts", config, "news", 0)
            (batch,) = receipt["batches"]
            assert batch["archive_sha256"] == result["archive_sha256"] and batch["confirmed_at"] > 0
            (status,) = b.call("publish", "status", config)
            assert status["publication"]["archive"]["deliveries"] == 3
            config_data = dict(data, archive=dict(data["archive"], automatic=True))
            write_policy(config, config_data)
            expect(b, "approval_changed", "check", config)
        # The producer's private roots are gone.
        assert not b.root.exists()
        with watches.bench() as consumer:
            offline(consumer, stream, result, 3)
            sha = result["archive_sha256"]
            seal = stream / f"archive/v1/complete/{sha}.json"
            wire = seal.read_bytes()
            record = json.loads(wire)
            assert digest(wire) == sha and len(record["manifest_sha256"]) == 3
            table = stream / record["key"]
            body = table.read_bytes()
            assert digest(body) == record["sha256"]
            if encoding == "parquet-zstd":
                assert body.startswith(b"PAR1") and body.endswith(b"PAR1")
            table.write_bytes(body[:-1] + bytes([body[-1] ^ 1]))
            expect(consumer, "archive_table_mismatch", "archive-verify", stream, sha)
            table.write_bytes(body)
            seal.write_bytes(wire.replace(b"archive/1", b"archive/2"))
            expect(consumer, "archive_digest_mismatch", "archive-verify", stream, sha)
            seal.write_bytes(wire)
            if sample:
                import shutil

                shutil.copytree(stream, sample / encoding / source)
        return {
            k: result[k]
            for k in ("encoding", "input", "bytes", "manifest_bytes", "expanded_bytes", "rows")
        }


def examples():
    root = Path(__file__).resolve().parents[2] / "examples/archives"
    with watches.bench() as b:
        for encoding, key in {
            "parquet-zstd": "47758f07494c6a29a963baf7d06b1316e927657393c59b0a6fb6f46b1a1acb57",
            "jsonl-zstd": "8853665568041909c37d194b2e3b274fbbe57d62f653652b1223e0a3f48462f5",
        }.items():
            stream = root / encoding / "a/news"
            (verified,) = b.call("publish", "archive-verify", stream, key)
            assert verified["encoding"] == encoding
            assert verified["records"] == verified["originals"] == 3
        watch = b.watch(TURN["watch"], extra="[sites.extraction]\nmin_body_chars=1")
        data = json.loads((root / "publication.json").read_bytes())
        assert data["grants"][0]["revision"] == watch_grant(b, watch)["revision"]
        for key in ("state", "out", "recipient"):
            (b.root / key).mkdir(mode=0o700)
        data.update(out=str(b.root / "out"), state=str(b.root / "state"))
        data["destinations"][0]["directory"] = str(b.root / "recipient")
        config = enable(b, data)
        (storage,) = b.call("publish", "status", config)[0]["publication"]["volumes"]
        if storage["pressure"]:
            # The 4 TB example reserves more than some test machines own.
            assert storage["reason"] in ("storage_reserve", "storage_inodes")
            data["volumes"][0].update(
                min_free_bytes=1 << 20,
                reserve_bytes=1 << 20,
                workspace_bytes=1 << 20,
                min_free_inodes=4,
                reserve_files=4,
            )
            config = enable(b, data)
        deliver(b, config, watch, "harbour", 1)
        assert b.call("publish", "run", config)[0]["verified"] == 1
        assert apply(b, config)["rows"] == 1
        assert b.call("publish", "retire", config, "news", 0)[0]["eligible"] == 0


def capacity():
    with (
        tempfile.TemporaryDirectory() as folder,
        installation(folder, options("parquet-zstd", max_read_bytes=4096)) as (
            b,
            watch,
            config,
            data,
        ),
    ):
        for i in range(6):
            deliver(b, config, watch, f"capacity-{i}", i + 1)
        b.call("publish", "run", config)
        expect(b, "archive_read_limit", "archive", config, "news", 0)
        assert not (stream_at(folder) / "archive").exists()
        assert not b.call("publish", "status", config)[0]["publication"]["archive"]["batches"]
        config = enable(b, dict(data, archive=options("parquet-zstd", max_file_bytes=4096)))
        first = apply(b, config)
        assert first["rows"] == 2 and first["expanded_bytes"] <= 4096
        config = enable(b, dict(data, archive=options("parquet-zstd", max_rows=1)))
        assert apply(b, config)["rows"] == 1
        config = enable(b, dict(data, archive=options("parquet-zstd", max_entries=2)))
        assert apply(b, config)["rows"] == 2 and apply(b, config)["rows"] == 1
        batches = b.call("publish", "archive-receipts", config, "news", 0)[0]["batches"]
        assert [(r["first"], r["through"]) for r in batches] == [(1, 2), (3, 3), (4, 5), (6, 6)]
        assert b.call("publish", "verify", stream_at(folder))[0]["records"] == 6


def unavailable():
    with tempfile.TemporaryDirectory() as folder, watches.bench() as b:
        watch = b.watch(TURN["watch"])
        path = b.root / "publication.json"
        data = policy(b.root, "a", [dict(id="news", directory=folder)], [watch_grant(b, watch)])
        write_policy(path, dict(data, archive=options("parquet-zstd")))
        expect(b, "archive_codec_unavailable", "prepare", path)
        assert not list((b.root / "state").iterdir())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--sample", type=Path)
    parser.add_argument("--without-parquet", action="store_true")
    args = parser.parse_args()
    watches.BINARY = args.binary.resolve()
    inventory()
    if args.without_parquet:
        unavailable()
    else:
        examples()
        capacity()
        for encoding in ARCHIVE["encodings"]:
            for route in ("recipient", "direct"):
                print(json.dumps(smoke(encoding, route, args.sample)), flush=True)
