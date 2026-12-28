"""Kill an instrumented Linux link of the collector and recover with the packaged CLI."""

import argparse
import contextlib
import fcntl
import hashlib
import json
import os
import shutil
import signal
import sqlite3
import subprocess
from pathlib import Path
from unittest.mock import patch

from control_delegation import alternate, approve, read_items, research_fixture, returned, setup
from control_fixtures import request, wait_until
from test_service_command import fixture


def maintenance(binary, *args):
    result = subprocess.run([binary, "maintenance", *args], capture_output=True)
    assert result.returncode == 0, (args, result.returncode, result.stdout, result.stderr)
    return json.loads(result.stdout)


def rollback_readers(binary, directory, *, bundle=False):
    prefix = ("bundle",) if bundle else ()
    args = (*prefix, "reader-rollback", directory)
    plan = maintenance(binary, *args)
    if plan["review"]["required"]:
        result = maintenance(binary, *args, plan["review_digest"], "--apply")
        assert result["records_verified"] and result["applied"]
        assert not maintenance(binary, *args)["review"]["required"]


def verified_backup(cli, injected):
    with fixture(cli) as f:
        f.settings()
        f.free("one")
        with f.running():
            mission = f.mission("one")
            f.reach(mission, "completed")
            f.items(mission)
        state = f.root / "state"
        good = f.root / "good"
        digest = maintenance(cli, "backup", state, good, "--apply")["sha256"]
        cases = [
            edge + name for name in ("write", "sync", "publish") for edge in ("before-", "after-")
        ]
        for point in [*cases, "quota", "size"]:
            dest = f.root / point
            result = subprocess.run(
                [injected, "maintenance", "backup", state, dest, "--apply"],
                env=dict(os.environ, GHN_FAULT=point),
                capture_output=True,
                timeout=10,
            )
            if point in cases:
                assert result.returncode == -signal.SIGKILL, (point, result)
            else:
                assert result.returncode > 0 and b"short write" in result.stdout, (point, result)
            assert dest.exists() == (point == "after-publish")
            if not dest.exists():
                assert maintenance(cli, "backup", state, dest, "--apply")["sha256"] == digest
            for snapshot in (good, dest):
                assert maintenance(cli, "verify", snapshot, digest)["sha256"] == digest
            print(json.dumps(dict(point=point, verified=True)), flush=True)


@contextlib.contextmanager
def fenced(f):
    """Assemble the strict, quiescent bundle layout without changing persisted absolute paths."""
    root = f.root / "installation"
    root.mkdir(mode=0o700, exist_ok=True)
    authority = root / "authority"
    authority.mkdir(mode=0o700, exist_ok=True)
    shutil.copyfile(f.root / "decisions.toml", authority / "decisions.toml")
    if (f.root / "names.json").exists():
        shutil.copyfile(f.root / "names.json", authority / "bindings.json")
    names = ("state", "out", "research", "runs", "originals")
    for name in names:
        folder = f.root / name
        folder.mkdir(mode=0o700, exist_ok=True)
        folder.rename(root / name)
    try:
        yield root
    finally:
        for name in names:
            (root / name).rename(f.root / name)


def refused(binary, *args):
    proc = subprocess.run([binary, "maintenance", "bundle", *args], capture_output=True, timeout=10)
    assert proc.returncode > 0, (args, proc.stdout)


def reclaim(cli, injected, point):
    with fixture(cli) as f:
        f.settings()
        f.free("one")
        with f.running():
            job = f.mission("one")
            f.reach(job, "completed")
            f.items(job)
        with fenced(f) as root:
            store = root / "originals"
            body = b"retained publication" * 4096
            published = store / hashlib.sha256(body).hexdigest()
            published.write_bytes(body)
            files = [store / (".partial-" + c * 64) for c in "abc"]
            files[0].write_bytes(body)
            files[1].hardlink_to(published)
            files[2].write_bytes(body[:99])
            command = ("bundle", "reclaim", root)
            plan = maintenance(cli, *command)
            assert plan["reclaimable_logical_bytes"] == len(body)
            assert plan["retained_partial_files"] == 1 and plan["redundant_partial_files"] == 2
            apply = (*command, plan["sha256"], "--apply")
            with files[0].open("rb") as locked:
                fcntl.flock(locked, fcntl.LOCK_EX)
                refused(cli, *apply[1:])
                assert all(path.exists() for path in files)
            result = subprocess.run(
                [injected, "maintenance", *apply],
                env=dict(os.environ, GHN_FAULT=point),
                capture_output=True,
                timeout=10,
            )
            assert result.returncode == -signal.SIGKILL, result
            assert not files[0].exists() and files[1].exists()
            refused(cli, *apply[1:])
            revised = maintenance(cli, *command)
            assert revised["redundant_partial_files"] == 1
            assert revised["reclaimable_logical_bytes"] == 0
            maintenance(cli, *command, revised["sha256"], "--apply")
            check = maintenance(cli, *command)
            assert check["redundant_partial_files"] == 0 and check["retained_partial_files"] == 1
            assert not files[1].exists() and published.read_bytes() == body
            assert files[2].read_bytes() == body[:99]
            assert len(read_items(root / "state" / "missions")) == 2
            print(json.dumps(dict(point=point, retained=1, reclaimed=2)), flush=True)


def totals(f):
    with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        assert db.execute("PRAGMA integrity_check").fetchone() == ("ok",)
        assert db.execute("SELECT count(*) FROM native_outbox").fetchone() == (0,)
        return sum(
            int(row[0])
            for row in db.execute("SELECT value FROM native_control WHERE kind='api_quota_units'")
        )


def acquisition(cli, injected, point):
    with fixture(injected) as f:
        f.settings('[recovery]\non_restart = "continue"\nmax_attempts = 2\n')
        f.free("one")
        with patch.dict(os.environ, GHN_FAULT=point), f.running() as proc:
            config = f.http(
                "POST",
                "/v1/configurations",
                dict(id="one", mode="mission", recipe="one", max_requests=50, max_seconds=60),
                status=201,
            )
            payload = dict(
                configuration_id="one", revision=config["revision"], idempotency_key="fault-key"
            )
            admitted = None
            with contextlib.suppress(ConnectionError):
                admitted = f.http("POST", "/v1/collections", payload, status=202)
            assert proc.wait(timeout=10) == -signal.SIGKILL
        f.binary = cli
        with f.running():
            mission = f.http("POST", "/v1/collections", payload, status=202)
            if admitted:
                assert mission["id"] == admitted["id"]
            f.reach(mission, "completed")
            f.items(mission)
            assert f.http("GET", "/health")["jobs"] == 1
            assert totals(f) == 0
        root = f.root / "state/missions"
        records = read_items(root)
        assert len(records) == 2 and len({row["url"] for row in records}) == 2, records
        if point.endswith(("-deliver", "-local-fallback")):
            expected = json.loads(
                (Path(__file__).parent / "fixtures/portable-processing.json").read_bytes()
            )["expected"]
            batches = list(root.rglob("*.items.jsonl.gz"))
            assert batches and all(p.stat().st_nlink == expected["delivery_links"] for p in batches)
            if point.startswith("after-") or point.endswith("-deliver"):
                assert (
                    len(list(root.rglob(".ghimera-object-*")))
                    == expected["published_staging_names"]
                )
        audit = maintenance(cli, "audit", f.root / "state")
        assert audit["pending_deliveries"] == 0 and audit["checked_batches"] >= 1
        if point == "before-local-fallback":
            # A named scratch file is not a published delivery. Keep it for review.
            (pending,) = root.rglob(".ghimera-object-*")
            assert pending.stat().st_nlink == audit["staging_files"] == 1
            assert audit["staging_bytes"] == pending.stat().st_size > 0
        print(json.dumps(dict(point=point, records=len(records))), flush=True)


def delegated(cli, injected, point):
    with research_fixture(injected, research_jobs=1) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        rule = catalog["delegations"]["notices"]
        catalog["profiles"]["study"]["limits"]["max_pages_per_round"] = 4
        rule.update(max_requests=3, max_units=3)
        _, catalog["sites"]["port"] = alternate(f, rule)
        file.write_text(json.dumps(catalog))
        start = "profiles/study/start"
        if point == "after-debit":
            f.binary = cli
            with f.running(*options):
                approve(f, file, catalog)
            assert totals(f) == 0
            with fenced(f) as root:
                snapshot, dest = f.root / "before-debit", f.root / "rollback"
                digest = maintenance(cli, "bundle", "backup", root, snapshot, "--apply")["sha256"]
                restore = ("restore", snapshot, dest, digest, "--current", root)
                token = maintenance(cli, "bundle", *restore)["review_digest"]
            f.binary = injected
        with patch.dict(os.environ, GHN_FAULT=point), f.running(*options) as proc:
            if point != "after-debit":
                approve(f, file, catalog)
            payload = dict(
                revision=request(f.sock, "profiles/study")["revision"],
                idempotency_key="fault-key",
                delegation=dict(binding="notices"),
            )
            job = request(f.sock, start, payload, 202)
            assert proc.wait(timeout=15) == -signal.SIGKILL
        f.binary = cli
        if point == "after-debit":
            assert totals(f) == 1
            with fenced(f):
                assert maintenance(cli, "bundle", "verify", snapshot, digest)["sha256"] == digest
                stale = maintenance(cli, "bundle", *restore)
                assert stale["refusal"] == "current_state_diverged" and "review_digest" not in stale
                refused(cli, *restore, "--reconciled", token, "--apply")
                assert not dest.exists()
            assert totals(f) == 1
        if point.endswith(("return", "release")):
            prefix = f.root / "research" / job["run_id"]
            assert not prefix.with_suffix(".output").exists()
            assert prefix.with_suffix(".prepared").exists() == (point != "after-release")
            assert prefix.with_suffix(".json").exists() == (point == "after-release")
            with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
                decision = db.execute(
                    "SELECT value FROM native_control WHERE kind='delegation-status' AND id=?",
                    (job["run_id"],),
                ).fetchone()
                assert json.loads(decision[0])["phase"] == (
                    "collecting" if point == "before-return" else "accepted"
                )
        route = "delegations/" + job["run_id"]
        expected = 2
        with f.running(*options):
            assert request(f.sock, start, payload, 202) == job
            if point == "after-debit":
                held = wait_until(
                    lambda: request(f.sock, route),
                    lambda r: r.get("hold") == "provider_outcome_unknown",
                )
                assert held["unsettled_attempt"] == totals(f) == 1
                decision = dict(
                    request_sha256=held["request_sha256"], attempt=1, action="retain_charge"
                )
                request(f.sock, route + "/reconcile", decision)
                request(f.sock, route + "/reconcile", decision, 409)
                expected += 1
            evidence, _ = returned(f, job)
            assert sorted(row["item"]["title"] for row in evidence["records"]) == ["north", "south"]
            assert totals(f) == evidence["usage"]["units"] == expected
        with f.running(*options):
            assert request(f.sock, start, payload, 202) == job
            assert request(f.sock, route)["phase"] == "accepted"
            assert totals(f) == expected
            assert len(read_items(f.root / "state/missions")) == 2
        print(json.dumps(dict(point=point, units=expected, records=2)), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("packaged", type=Path)
    parser.add_argument("instrumented", type=Path)
    parser.add_argument("cases", nargs="*")
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires enabled assertions")
    cli, injected = str(args.packaged.resolve()), str(args.instrumented.resolve())
    cases = (
        "backup",
        "reclaim",
        "admit",
        "enqueue",
        "deliver",
        "ack",
        "debit",
        "return",
        "release",
    )
    if set(args.cases).difference(cases):
        parser.error(
            "select a boundary without a before- or after- prefix from " + ", ".join(cases)
        )
    for case in args.cases or cases:
        if case == "backup":
            verified_backup(cli, injected)
            continue
        test = delegated if case in ("debit", "return", "release") else acquisition
        if case == "reclaim":
            test = reclaim
        for edge in ("before-", "after-"):
            test(cli, injected, edge + case)


if __name__ == "__main__":
    main()
