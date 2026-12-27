"""Exercise native delivery on actual full filesystems using an isolated synthetic watch."""

# ruff: noqa: E402
import contextlib
import gzip
import hashlib
import json
import os
import signal
import sqlite3
import sys
from pathlib import Path

base = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(base / "native/tests"), str(base / "scripts")]
from control_artifacts import idle
from control_delegation import read_items
from control_transfers import receipt
from test_service_command import Fixture
from verify_install import fill


def pending(f):
    with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
        assert db.execute(
            "SELECT count(*) FROM native_outbox_raw WHERE sha NOT IN "
            "(SELECT raw_sha FROM native_outbox)"
        ).fetchone() == (0,)
        return db.execute(
            "SELECT o.attempt_count,o.raw_sha,r.body FROM native_outbox AS o "
            "LEFT JOIN native_outbox_raw AS r ON r.sha=o.raw_sha"
        ).fetchall()


def output(f, edge):
    out = f.root / "out"
    recipe = f.root / "one.toml"
    recipe.write_text(
        recipe.read_text().replace(', {kind = "item", url = "https://one.test/held-one"}', "")
    )
    original = (f.root / "bodies/one-plain").read_bytes()
    sha = hashlib.sha256(original).hexdigest()
    with f.running("--raw-store", kill=True) as proc, fill(out, 1 << 20):
        config = f.http(
            "POST", "/v1/configurations", dict(id="live", mode="standing", recipe="one"), status=201
        )
        if edge == "batch":
            # One block for the compressed raw body. The items file cannot fit.
            fs = os.statvfs(out)
            os.truncate(out / "load", (fs.f_blocks - 1) * fs.f_frsize)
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
        failed = receipt(f, watch)
        assert failed["feed"]["delivery_pending"] and failed["feed"]["written"] == 0
        assert not read_items(out)
        assert os.statvfs(out).f_bavail == 0
        assert len(list(out.rglob("*.gz"))) == int(edge == "batch")
        assert pending(f) == [(1, sha, original)]
        proc.kill()
        assert proc.wait(timeout=5) == -signal.SIGKILL

    # A delivery-only retry must work even without a source.
    (f.root / "bodies/one-plain").unlink()
    with f.running("--raw-store"):
        f.act(watch, "retry_delivery", key="resume")
        idle(f, watch)
        renewed = receipt(f, watch)
        assert renewed["feed"]["written"] == 1 and not renewed["feed"]["delivery_pending"]
        assert not renewed["hosts"] and not renewed["worker_calls"] and renewed["candidates"] == 0
        (batch,) = renewed["feed"]["batches"]
        (entry,) = batch["keys"]
        assert hashlib.sha256((out / entry["key"]).read_bytes()).hexdigest() == entry["sha256"]
        assert not pending(f)
        (item,) = read_items(out)
        assert item["version"] == 1 and item["watch"]["body_sha256"] == sha
        raw = out / item["provider_record"]["raw"]["key"]
        assert gzip.decompress(raw.read_bytes()) == original
        assert len(list(out.rglob("*.gz"))) == 2
        f.act(watch, "retry_delivery", key="resume")
        idle(f, watch)
        assert read_items(out) == [item]
    print(json.dumps(dict(edge=edge, pending=1, delivered=1, acquired_again=0)), flush=True)


def wal(f):
    with f.running("--raw-store", kill=True) as proc:
        mission = f.mission("one", "blocked")
        f.began("one")
        state = f.root / "state"
        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
            assert db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone()[0] == 0
        original = (f.root / "bodies/one-plain").read_bytes()
        held = [(0, hashlib.sha256(original).hexdigest(), original)]
        assert pending(f) == held
        with fill(state, 16 << 20):
            f.free("one")
            assert proc.wait(timeout=15) == 1
            failure = json.loads((f.root / "log").read_text().splitlines()[-1])
            assert failure["event"] == "error" and failure["detail"] == "collector storage full"
    assert pending(f) == held
    with f.running("--raw-store"):
        assert f.mission("one", "blocked")["id"] == mission["id"]
        f.reach(mission, "completed")
        assert f.items(mission)["feed"]["written"] == 2
        assert not pending(f)
    items = read_items(f.root / "state/missions")
    assert sorted((item["title"], item["version"]) for item in items) == [
        ("one held-one", 1),
        ("one plain", 1),
    ]
    for item in items:
        raw = state / "missions" / mission["id"] / item["provider_record"]["raw"]["key"]
        assert (
            hashlib.sha256(gzip.decompress(raw.read_bytes())).hexdigest()
            == item["watch"]["body_sha256"]
        )
    print(json.dumps(dict(edge="wal", pending=1, delivered=2, duplicates=0)), flush=True)


if __name__ == "__main__":
    site = Path("/tmp/site")

    def disposable(name, expected):
        target = site / name
        if not os.path.ismount(target):
            return False
        fs = os.statvfs(target)
        return fs.f_blocks * fs.f_frsize == expected and not any(target.iterdir())

    if not __debug__ or not disposable("out", 1 << 20) or not disposable("state", 16 << 20):
        raise SystemExit("use scripts/check-evidence-pressure.sh")
    for root in (site, site / "state", site / "out"):
        root.chmod(0o700)
    trial = Fixture(sys.argv[1], site)
    trial.settings('[recovery]\non_restart = "continue"\nmax_attempts = 2\n')
    if sys.argv[2] == "wal":
        wal(trial)
    else:
        output(trial, sys.argv[2])
