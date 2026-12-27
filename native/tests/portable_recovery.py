"""Transfer writer ownership with no access to the live installation during restore."""

import argparse
import fcntl
import json
import os
import shutil
import sqlite3
from contextlib import closing
from pathlib import Path

import test_watch_command as watches
from control_artifacts import idle, launch
from control_delegation import alternate, research_fixture, setup
from control_resilience import fenced, maintenance, refused
from control_turnover import requests
from portable_trial import deliver, enable, policy, watch_grant
from portable_upgrade import cut
from test_service_command import fixture

TRIAL = json.loads((Path(__file__).parent / "fixtures/portable-recovery.json").read_text())


def bundle(*args):
    return maintenance(watches.BINARY, "bundle", *args)


def deny(*args):
    refused(watches.BINARY, *args)


def cut_point(edge, point):
    event = {"writer_fence": "writer", "publication": "publish"}.get(point, point)
    return edge + ("-" if event == "publish" else "-witness-") + event


def seal(root, vault, fault=None, point="", edge="after"):
    vault.mkdir(mode=0o700)
    plan = bundle("fence", root, vault)
    assert plan["witness"]["state"] == "empty" and not list(vault.iterdir())
    apply = ("fence", root, vault, plan["review_digest"], "--apply")
    if point in ("intent", "writer_fence", "seal"):
        cut(fault, cut_point(edge, point), "maintenance", "bundle", *apply)
        status = bundle("witness-status", vault)
        state = "preparing"
        if point == "seal" and edge == "after":
            state = "sealed"
        if point == "intent" and edge == "before":
            state = "empty"
        assert status["state"] == state
        if state != "sealed":
            deny(
                "restore",
                root.parent / "backup",
                root.parent / "new",
                plan["sha256"],
                "--witness",
                vault,
                status["witness_sha256"],
            )
    proof = bundle(*apply)["witness"]
    assert proof["state"] == "sealed" and proof == bundle("fence", root, vault)["witness"]
    assert proof["snapshot"] == plan["sha256"]
    deny("audit", root)
    return proof["witness_sha256"]


def backup(f):
    with fenced(f) as root:
        return bundle("backup", root, f.root / "backup", "--apply")["sha256"]


def stale(f, previous, case):
    vault = f.root / "escrow"
    with fenced(f) as root:
        token = seal(root, vault)
        current = bundle("witness-status", vault)
        assert current["snapshot"] != previous
        restore = (
            "restore",
            f.root / "backup",
            f.root / "new",
            previous,
            "--witness",
            vault,
            token,
        )
        deny(*restore)
        deny(*restore, "--reconciled", previous, "--apply")
        assert not (f.root / "new").exists()
        assert bundle("witness-status", vault) == current
        assert bundle("release", root, vault, token, "--apply")["state"] == "revoked"
        assert bundle("audit", root)["sha256"] == current["snapshot"]
    return case


def debit(f):
    with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        return sum(
            int(value)
            for (value,) in db.execute(
                "SELECT value FROM native_control WHERE kind='api_quota_units'"
            )
        )


def watch(b):
    remote = b.root / "receiver"
    remote.mkdir(mode=0o700)
    recipe = b.watch("harbour")
    config = enable(
        b,
        policy(
            b.root, "primary", [dict(id="news", directory=str(remote))], [watch_grant(b, recipe)]
        ),
    )
    deliver(b, config, recipe, "start", "X")
    return config


def later_changes():
    with watches.bench() as b:
        config = watch(b)
        before = backup(b)
        b.decide("fixture", "two.test")
        cases = {stale(b, before, "authority_revocation")}
        b.decide("fixture", "one.test", "two.test")
        previous = backup_to_new_path(b)
        (report,) = b.call("publish", "run", config)
        assert report["verified"] == 1
        cases.add(stale(b, previous, "accepted_delivery"))
        reconnect(b)
        (quiet,) = b.call("publish", "run", config)
        assert quiet["verified"] == quiet["publication"]["pending"] == 0
        (verified,) = b.call("publish", "verify", b.root / "receiver/portable/v1/primary/news")
        assert verified["deliveries"] == verified["records"] == 1
    with fixture(watches.BINARY) as f:
        f.settings()
        f.free("one")
        with f.running():
            pass
        previous = backup(f)
        with f.running():
            job = f.mission("one")
            f.reach(job, "completed")
            receipt = f.items(job)
        cases.add(stale(f, previous, "mission_admission"))
        count = requests(f)
        reconnect(f)
        with f.running():
            assert f.mission("one")["id"] == job["id"]
            assert f.items(job) == receipt
        assert requests(f) == count
    with research_fixture(watches.BINARY) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        _, catalog["sites"]["port"] = alternate(f, catalog.pop("delegations")["notices"])
        file.write_text(json.dumps(catalog))
        with f.running(*options):
            pass
        assert debit(f) == 0
        previous = backup(f)
        with f.running(*options):
            monitor = idle(f, launch(f, "monitor", "watch", run_now=True))
            assert monitor["run_count"] == 1
        assert debit(f) == 2
        cases.add(stale(f, previous, "provider_debit"))
        count = requests(f)
        reconnect(f)
        with f.running(*options):
            replay = idle(f, launch(f, "monitor", "watch", run_now=True))
            assert replay["id"] == monitor["id"] and replay["run_count"] == 1
        assert debit(f) == 2 and requests(f) == count
    assert cases == set(TRIAL["newer_than_snapshot"])


def backup_to_new_path(b):
    for name in ("backup", "escrow"):
        (b.root / name).rename(b.root / ("previous-" + name))
    return backup(b)


def use_copy(f, dest):
    for name in ("state", "out", "originals", "research", "runs"):
        (f.root / name).rename(f.root / ("old-" + name))
        (dest / name).rename(f.root / name)


def reconnect(f):
    """Replace the fixture's active stores with the audited, current copy."""
    vault = f.root / "final-witness"
    snapshot = f.root / "latest"
    dest = f.root / "replacement"
    with fenced(f) as root:
        digest = bundle("backup", root, snapshot, "--apply")["sha256"]
        token = seal(root, vault)
        restore = ("restore", snapshot, dest, digest, "--witness", vault, token)
        review = bundle(*restore)["review_digest"]
        bundle(*restore, "--reconciled", review, "--apply")
        assert bundle("audit", dest)["sha256"] == digest
    use_copy(f, dest)


def proof_checks(root, restore):
    _, snap, new, digest, _, vault, token = restore
    deny("restore", snap, new, digest)
    deny(*restore[:-1], "0" * 64)
    deny(*restore[:-2], root.parent / "absent", token)
    cloned = root.parent / "cloned"
    shutil.copytree(vault, cloned)
    deny(*restore[:-2], cloned, token)
    deny("fence", snap, vault)
    link = root.parent / "link"
    link.symlink_to(vault)
    deny(*restore[:-2], link, token)
    extra = vault / "extra"
    extra.touch()
    deny(*restore)
    extra.unlink()
    current = vault / "current.json"
    wire = current.read_bytes()
    saved = cloned / "record"
    current.rename(saved)
    deny(*restore)
    current.symlink_to(saved)
    deny(*restore)
    current.unlink()
    saved.rename(current)
    current.write_bytes(wire.replace(b'"sealed":true', b'"sealed":null'))
    deny(*restore)
    current.write_bytes(wire)
    locked = os.open(vault, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(locked, fcntl.LOCK_EX)
        deny(*restore)
    finally:
        os.close(locked)
    deny(*restore, "--reconciled", token, "--apply")
    assert not new.exists()


def transfer(injected=None, point="", edge="after"):
    with watches.bench() as b:
        config = watch(b)
        digest = backup(b)
        vault = b.root / "escrow"
        snap = b.root / "backup"
        dest = b.root / "installed"
        with fenced(b) as root:
            token = seal(root, vault, injected, point, edge)
            restore = ("restore", snap, dest, digest, "--witness", vault, token)
            if point == "release":
                release = ("release", root, vault, token, "--apply")
                cut(injected, cut_point(edge, point), "maintenance", "bundle", *release)
                deny(*restore)
                deny("audit", root)
                bundle(*release)
                assert bundle("audit", root)["sha256"] == digest
                deny(*restore)
                return
            if not point:
                proof_checks(root, restore)
            plan = bundle(*restore)
            assert plan["current_matches"] and not plan["applied"] and not dest.exists()
            apply = (*restore, "--reconciled", plan["review_digest"], "--apply")
            sealed = (vault / "current.json").read_bytes()
            consumed = point == "confirmation" and edge == "after"
            if point in ("claim", "vote", "publication", "confirmation"):
                cut(injected, cut_point(edge, point), "maintenance", "bundle", *apply)
                status = bundle("witness-status", vault)
                published = point == "confirmation" or (point == "publication" and edge == "after")
                assert dest.exists() == published
                if point == "claim" and edge == "before":
                    assert status["state"] == "sealed"
                else:
                    assert status["state"] == ("consumed" if consumed else "claimed")
                    deny("restore", snap, b.root / "other", *restore[3:])
                    deny("release", root, vault, token, "--apply")
                    deny("revoke", vault, token, "--apply")
                if published and not consumed:
                    # A copy with the same bytes must not complete someone else's claim.
                    original = b.root / "original-claim"
                    dest.rename(original)
                    shutil.copytree(original, dest)
                    deny(*apply)
                    dest.rename(b.root / "duplicate")
                    original.rename(dest)
            if not consumed:
                assert bundle(*apply)["witness"]["state"] == "consumed"
            assert bundle("audit", dest)["sha256"] == digest
            deny(*apply)
            deny("release", root, vault, token, "--apply")
            assert bundle("witness-status", vault)["state"] == "consumed"
            if not point:
                current = vault / "current.json"
                closed = current.read_bytes()
                current.write_bytes(sealed)
                deny("restore", snap, b.root / "other", *restore[3:])
                current.write_bytes(closed)
        b.call("publish", "run", config, code=1)
        use_copy(b, dest)
        dest.rename(b.root / "residue")
        deny(*apply)
        (first,) = b.call("publish", "run", config)
        assert first["verified"] == 1
        (again,) = b.call("publish", "run", config)
        assert again["verified"] == again["publication"]["pending"] == 0
        (verified,) = b.call("publish", "verify", b.root / "receiver/portable/v1/primary/news")
        assert verified["deliveries"] == verified["records"] == 1


def interruptions():
    for point in [*TRIAL["terminations"], "vote"]:
        for edge in ("before", "after"):
            yield edge, point


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--fault")
    args = parser.parse_args()
    watches.BINARY = args.binary
    transfer()
    later_changes()
    if args.fault:
        for edge, point in interruptions():
            transfer(args.fault, point, edge)
            print(cut_point(edge, point), "recovered", flush=True)
    print("detached recovery, approval freshness, receipts and replay verified")


if __name__ == "__main__":
    main()
