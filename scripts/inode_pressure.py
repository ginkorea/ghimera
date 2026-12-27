"""Exercise delivery isolation and atomic backup with file entries exhausted."""

# ruff: noqa: E402
import errno
import gzip
import hashlib
import json
import os
import signal
import subprocess
import sys
from contextlib import contextmanager
from pathlib import Path

base = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(base / "native/tests"), str(base / "scripts")]
from control_artifacts import idle
from control_delegation import read_items
from control_resilience import maintenance
from control_transfers import receipt
from evidence_pressure import pending
from test_service_command import Fixture

FIXTURES = base / "native/tests/fixtures"
SPEC = json.loads((FIXTURES / "resilience-inodes.json").read_bytes())
WATCH = SPEC["watch"]
LIVE = json.loads((FIXTURES / WATCH["fixture"]).read_bytes())["live"]


def disposable(path, plan):
    fs = os.statvfs(path)
    return (
        os.path.ismount(path)
        and fs.f_blocks * fs.f_frsize == plan["volume_bytes"]
        and fs.f_files == plan["inodes"]
        and not any(path.iterdir())
    )


@contextmanager
def exhausted(directory, plan):
    # Work only on dedicated tiny inode tables. Each reservation is empty.
    reserved = []
    try:
        for i in range(plan["inodes"]):
            path = directory / f"reserve-{i}"
            try:
                path.touch(exist_ok=False)
            except OSError as exc:
                if exc.errno != errno.ENOSPC:
                    raise
                break
            reserved.append(path)
        else:
            raise AssertionError("inode limit not reached")
        assert os.statvfs(directory).f_favail == 0
        for _ in range(plan["remaining"]):
            reserved.pop().unlink()
        fs = os.statvfs(directory)
        assert fs.f_favail == plan["remaining"] and fs.f_bavail > 0
        yield fs.f_frsize * fs.f_bavail
        assert os.statvfs(directory).f_favail == plan["remaining"]
    finally:
        for path in reserved:
            path.unlink()


def recover_delivery(f, pressure):
    output = f.root / "out"
    source = f.root / "bodies/one-plain"
    second = b"<article><h1>one updated</h1><p>Evidence, second edition.</p></article>"
    digest = hashlib.sha256(second).hexdigest()
    assert digest == WATCH["sha256"]
    other = SPEC["independent"]["site"]
    f.free("one")
    f.free(other)
    with f.running("--raw-store", kill=True) as process:
        config = f.http(
            "POST", "/v1/configurations", dict(id="live", mode="standing", recipe="one"), status=201
        )
        watch = f.http(
            "POST",
            "/v1/collections",
            dict(
                configuration_id="live",
                revision=config["revision"],
                idempotency_key="live",
                run_now=True,
            ),
            status=202,
        )
        idle(f, watch)
        prior = read_items(output)
        assert len(prior) == LIVE["delivered_originals"] and not pending(f)
        source.write_bytes(second)
        with pressure as free:
            f.act(watch, "run_now", key="change")
            idle(f, watch)
            feed = receipt(f, watch)["feed"]
            assert feed["delivery_pending"] and not feed["written"]
            assert read_items(output) == prior
            mission = f.mission(other)
            f.reach(mission, "completed")
            assert f.items(mission)["feed"]["written"] == SPEC["independent"]["deliveries"]
            assert pending(f) == [(WATCH["first_attempt_pending"], digest, second)]
            process.kill()
            assert process.wait(timeout=5) == -signal.SIGKILL
    source.unlink()
    with f.running("--raw-store"):
        for _ in range(2):
            f.act(watch, "retry_delivery", key="resume")
            idle(f, watch)
            renewed = receipt(f, watch)
            assert renewed["feed"]["written"] == 1 and not renewed["feed"]["delivery_pending"]
            assert (
                not renewed["hosts"]
                and not renewed["worker_calls"]
                and renewed["candidates"] == WATCH["source_requests_after_kill"]
            )
            rows = read_items(output)
            assert len(rows) == WATCH["deliveries"] and all(item in rows for item in prior)
            editions = sorted(
                (item["version"], item["watch"]["body_sha256"])
                for item in rows
                if item["url"] == WATCH["edit"]
            )
            assert editions == list(
                zip(WATCH["versions"], [LIVE["first_sha256"], digest], strict=True)
            )
            for item in rows:
                raw = output / item["provider_record"]["raw"]["key"]
                assert (
                    hashlib.sha256(gzip.decompress(raw.read_bytes())).hexdigest()
                    == item["watch"]["body_sha256"]
                )
            assert len(pending(f)) == SPEC["pending_after_recovery"]
        assert f.mission(other)["id"] == mission["id"]
    separate = read_items(f.root / "state/missions" / mission["id"])
    assert len(separate) == SPEC["independent"]["deliveries"]
    return dict(
        delivery_free_bytes=free,
        watch=len(rows),
        independent=len(separate),
        pending=len(pending(f)),
        replay_candidates=renewed["candidates"],
        versions=[version for version, _ in editions],
    )


def backups(f, copies):
    # The output volume is a mount point. Keep it in place and move the
    # temporary harness and configuration out of the stopped installation.
    setup = f.root.parent / "setup"
    setup.mkdir()
    for path in list(f.root.iterdir()):
        if path.name not in ("state", "out"):
            path.rename(setup / path.name)
    for part in ("originals", "runs", "research", "authority"):
        (f.root / part).mkdir(mode=0o700)
    (setup / "decisions.toml").rename(f.root / "authority/decisions.toml")
    backup = ("bundle", "backup", f.root)
    first, failed, retry = (copies / n for n in ("first", "failed", "retry"))
    initial = maintenance(f.binary, *backup, first, "--apply")
    assert initial["checked_raw_links"] == SPEC["verified_raw_links"]
    digest = initial["sha256"]
    with exhausted(copies, SPEC["backup"]) as free:
        # Two entries suffice for staging and the first directory, not publication.
        before = set(copies.iterdir())
        failure = subprocess.run(
            [f.binary, "maintenance", *backup, failed, "--apply"], capture_output=True, timeout=15
        )
        assert failure.returncode == 1 and b"cannot stage a new object" in failure.stdout, (
            failure.stdout
        )
        unexpected = set(copies.iterdir()) - before
        assert len(unexpected) == SPEC["failed_publications"] and not failed.exists()
        assert set(copies.iterdir()) == before
    assert maintenance(f.binary, *backup, retry, "--apply")["sha256"] == digest
    assert set(copies.iterdir()) == {first, retry}
    checked = 0
    for snapshot in (first, retry):
        proof = maintenance(f.binary, "bundle", "verify", snapshot, digest)
        assert (
            proof["sha256"] == digest and proof["checked_raw_links"] == SPEC["verified_raw_links"]
        )
        checked += 1
    assert checked == SPEC["verified_snapshots"]
    return dict(
        backup_free_bytes=free,
        raw_links=proof["checked_raw_links"],
        verified=checked,
        failed_publications=len(unexpected),
    )


if __name__ == "__main__":
    root, copies = Path("/tmp/site"), Path("/tmp/copies")
    if (
        not __debug__
        or not disposable(root / "out", SPEC["delivery"])
        or not disposable(copies, SPEC["backup"])
        or set(root.iterdir()) != {root / "out"}
        or set(root.parent.iterdir()) != {root, copies}
    ):
        raise SystemExit("use scripts/check-inode-pressure.sh")
    root.chmod(0o700)
    item = Fixture(sys.argv[1], root)
    item.settings('[recovery]\non_restart = "continue"\nmax_attempts = 2\n')
    delivered = recover_delivery(item, exhausted(root / "out", SPEC["delivery"]))
    snapshot = backups(item, copies)
    print(json.dumps({**delivered, **snapshot}))
