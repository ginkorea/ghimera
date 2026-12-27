"""Kill an instrumented Linux link of the collector and recover with the packaged CLI."""

import argparse
import contextlib
import json
import os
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
    assert result.returncode == 0, (args, result.stderr)
    return json.loads(result.stdout)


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
        records = read_items(f.root / "state/missions")
        assert len(records) == 2 and len({row["url"] for row in records}) == 2, records
        audit = maintenance(cli, "audit", f.root / "state")
        assert audit["pending_deliveries"] == 0 and audit["checked_batches"] >= 1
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
        with patch.dict(os.environ, GHN_FAULT=point), f.running(*options) as proc:
            approve(f, file, catalog)
            payload = dict(
                revision=request(f.sock, "profiles/study")["revision"],
                idempotency_key="fault-key",
                delegation=dict(binding="notices"),
            )
            job = request(f.sock, start, payload, 202)
            assert proc.wait(timeout=15) == -signal.SIGKILL
        f.binary = cli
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
    for case in args.cases or (
        "backup",
        "admit",
        "enqueue",
        "deliver",
        "ack",
        "debit",
        "return",
        "release",
    ):
        if case == "backup":
            verified_backup(cli, injected)
            continue
        test = delegated if case in ("debit", "return", "release") else acquisition
        for edge in ("before-", "after-"):
            test(cli, injected, edge + case)


if __name__ == "__main__":
    main()
