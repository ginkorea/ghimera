"""Qualify compressed archival against the original service, approval and readback fixtures."""

import argparse
import json
import signal
import subprocess
import tempfile
import time
from pathlib import Path

import portable_research
import portable_s3
import portable_service
import portable_trial
from archive_samples import ARCHIVE
from archive_trial import expect
from portable_trial import deliver, enable, policy, watch_grant, watches, write_policy


def verify_copy(binary, stream, receipts):
    def read(*args):
        return json.loads(subprocess.check_output([binary, "publish", *args], timeout=30))

    with tempfile.TemporaryDirectory() as folder:
        dest = Path(folder) / stream.parent.name / stream.name
        dest.parent.mkdir(mode=0o700)
        before = read("verify", stream)
        for batch in reversed(receipts):
            anchor = batch["archive_sha256"]
            assert batch["confirmed_at"] > 0
            checked = read("archive-verify", stream, anchor, "--restore", dest)
            assert checked["records"] == batch["rows"]
        assert before == read("verify", dest)
        for f in dest.rglob("*"):
            if f.is_file():
                assert f.read_bytes() == (stream / f.relative_to(dest)).read_bytes()
        return {
            k: before[k]
            for k in ("records", "originals", "media", "citations", "bindings", "relationships")
        }


def backfill(binary, encoding, config):
    data = json.loads(config.read_bytes())
    data["archive"] = dict(
        encoding=encoding, grants=[v["id"] for v in data["grants"]], max_entries=1
    )
    with watches.bench() as b:
        # Even a separate deletion opt-in cannot make a protected grant eligible.
        for grant in data["grants"]:
            if (
                grant["mode"] in ("mission", "research")
                or grant["originals"] != "required"
                or grant.get("protected_data")
            ):
                retire = dict(grants=[grant["id"]], min_age_seconds=0, automatic=True)
                write_policy(config, dict(data, archive=dict(data["archive"], retire=retire)))
                expect(b, "retirement_replay_required", "prepare", config)
        write_policy(config, data)
        review = b.call("publish", "prepare", config)[0]
        b.call("publish", "approve", config, review["review_sha256"])
        for dest in data["destinations"]:
            name = dest["id"]
            stream = (
                Path(dest["directory"])
                / dest.get("prefix", "")
                / "portable/v1"
                / data["producer"]
                / name
            )
            if not stream.exists():
                assert not b.call("publish", "archive", config, name, 0)[0]["rows"]
                continue
            plans = []
            expect(b, "retirement_disabled", "retire", config, name, 0)
            args = ("publish", "archive", config, name, 0)
            for _ in range(len(list((stream / "complete").glob("*.json")))):
                plan = b.call(*args)[0]
                assert plan["rows"] and plan["first"] == plan["through"]
                applied = b.call(*args, "--apply", plan["review_sha256"])[0]
                assert applied == dict(plan, applied=True)
                plans.append(plan["archive_sha256"])
            assert b.call(*args)[0]["rows"] == 0
            expect(b, "retirement_disabled", "retire", config, name, 0)
            receipts = b.call("publish", "archive-receipts", config, name, 0)[0]["batches"]
            assert plans and plans == [row["archive_sha256"] for row in receipts]
            print(
                json.dumps(
                    dict(
                        encoding=encoding,
                        producer=data["producer"],
                        destination=name,
                        **verify_copy(binary, stream, receipts),
                    )
                ),
                flush=True,
            )


def shared(binary, encoding):
    def qualify(config):
        backfill(binary, encoding, config)

    watches.BINARY = binary
    portable_trial.shared(binary, archive=qualify)
    portable_trial.media(archive=qualify)
    portable_trial.metadata_only(archive=qualify)
    portable_trial.request_scope(archive=qualify)
    portable_service.watch_and_mission(binary, archive=qualify)
    with tempfile.TemporaryDirectory() as folder:
        portable_research.direct(binary, Path(folder), archive=qualify)
        portable_research.research(binary, Path(folder), archive=qualify)


def remote(binary, encoding):
    watches.BINARY = binary
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        with portable_s3.receiver(root) as server, watches.bench() as b:
            server.pause = "/archive/v1/complete/"
            watch = b.watch("harbour")
            grant = watch_grant(b, watch, "remote")
            archive = dict(
                encoding=encoding,
                grants=[grant["id"]],
                retire=dict(grants=[grant["id"]], min_age_seconds=0),
            )
            config = enable(
                b, policy(b.root, "node", [portable_s3.target(server)], [grant], archive=archive)
            )
            deliver(b, config, watch, "remote-1", 1)

            def send(action, *args, code=0):
                return portable_s3.send(binary, action, config, *args, code=code)

            send("run")
            args = ("remote", "0")
            plan = send("archive", *args)
            command = [
                binary,
                "publish",
                "archive",
                config,
                *args,
                "--apply",
                plan["review_sha256"],
            ]
            with subprocess.Popen(command, env=portable_s3.ENV) as writer:
                try:
                    assert server.committed.wait(10)
                    writer.kill()
                    assert writer.wait(timeout=10) == -signal.SIGKILL
                finally:
                    server.release.set()
                    if writer.poll() is None:
                        writer.kill()
            server.pause = "/never/"
            resumed = send("archive", *args)
            assert resumed["resume"] and resumed["archive_sha256"] == plan["archive_sha256"]
            assert send("archive", *args, "--apply", resumed["review_sha256"])["applied"]
            assert len(server.puts) == 6 and set(server.puts.values()) == {1}
            receipt = send("archive-receipts", *args)["batches"]
            token = send("retire", *args)["review_sha256"]
            server.offline = True
            send("retire", *args, "--apply", token, code=1)
            assert len(list((b.root / "out").rglob("*.gz"))) == 2
            server.offline = False
            assert send("retire", *args, "--apply", token)["applied"]
            assert not list((b.root / "out").rglob("*.gz"))
            assert not send("run")["verified"] and server.puts.total() == 6
        proof = verify_copy(binary, root / "bucket/fixed/portable/v1/node/remote", receipt)
        print(json.dumps(dict(encoding=encoding, destination="remote", **proof)), flush=True)


def interrupted(binary, shutdown):
    watches.BINARY = binary
    with (
        tempfile.TemporaryDirectory() as folder,
        portable_s3.receiver(Path(folder)) as server,
        watches.bench() as b,
    ):
        server.pause = "/archive/v1/tables/"
        watch = b.watch("port")
        grant = watch_grant(b, watch, "remote")
        archive = dict(
            encoding="parquet-zstd",
            grants=[grant["id"]],
            automatic=True,
            flush_seconds=0,
            max_seconds=60 if shutdown else 1,
        )
        config = enable(
            b, policy(b.root, "node", [portable_s3.target(server)], [grant], archive=archive)
        )
        deliver(b, config, watch, "edition", 1)
        action = "serve" if shutdown else "run"
        command = [binary, "publish", action, config]
        with subprocess.Popen(command, env=portable_s3.ENV, stdout=subprocess.PIPE) as worker:
            try:
                assert server.committed.wait(10)
                start = time.monotonic()
                if shutdown:
                    worker.terminate()
                result, _ = worker.communicate(timeout=5)
                assert time.monotonic() - start < 5 and worker.returncode == (0 if shutdown else 1)
                status = json.loads(result)["publication"]["archive"]
                assert status["unconfirmed"] == 1 and status["retired"] == 0
                if not shutdown:
                    assert status["issues"][0]["reason"] == "transfer_interrupted", status
            finally:
                server.pause = "/never/"
                server.release.set()
                if worker.poll() is None:
                    worker.kill()
        status = portable_s3.send(binary, "run", config)["publication"]["archive"]
        assert status["unconfirmed"] == 0 and status["deliveries"] == 1 and not status["issues"]
        assert len(server.puts) == 6 and set(server.puts.values()) == {1}


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--encoding", choices=ARCHIVE["encodings"])
    parser.add_argument("--only", choices=("remote", "shared"))
    args = parser.parse_args()
    if args.only != "shared" and args.encoding != "jsonl-zstd":
        interrupted(args.binary.resolve(), False)
        interrupted(args.binary.resolve(), True)
    for encoding in [args.encoding] if args.encoding else ARCHIVE["encodings"]:
        if args.only != "shared":
            remote(args.binary.resolve(), encoding)
        if args.only != "remote":
            shared(args.binary.resolve(), encoding)
