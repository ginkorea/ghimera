"""Destructive tests for the disposable, offline qualification guest only."""

import contextlib
import errno
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import time
import tomllib
from pathlib import Path

from control_delegation import read_items
from control_fixtures import wait_until
from relocated_bundle import checked_output, restore_and_check
from relocated_history import EXPECTED, check_transfer, verify_history
from test_service_command import Fixture, fixture

PLAN = json.loads((Path(__file__).parent / "fixtures/resilience-guest.json").read_bytes())
BINARY = "/opt/ghimera/current/bin/ghimera-native"


def maintenance(*args):
    return json.loads(subprocess.check_output([BINARY, "maintenance", *args]))


def verify_items(state, jobs, plan):
    audit = maintenance("audit", state)
    assert audit["database"] == "ok"
    assert audit["pending_deliveries"] == plan.get("pending_after_recovery", 0)
    assert audit["checked_originals"] == len(jobs) * plan["items_per_job"]
    assert {p.name for p in (state / "missions").iterdir()} == set(jobs)
    for job, site in jobs.items():
        rows = read_items(state / "missions" / job)
        assert len(rows) == plan["items_per_job"]
        assert {r["version"] for r in rows} == {plan.get("version", 1)}
        assert {r["url"] for r in rows} == {
            f"https://{site}.test/plain",
            f"https://{site}.test/held-{site}",
        }
    return audit["checked_originals"]


@contextlib.contextmanager
def exhaust_blocks(root, plan):
    filler = root / "filler"
    with filler.open("xb", buffering=0) as out:
        try:
            block = bytes(os.statvfs(root).f_frsize)
            for _ in range(plan["hard_limit_kib"] * 1024 // len(block) + 1):
                assert out.write(block) == len(block)
        except OSError as exc:
            assert errno.errorcode[exc.errno] == plan["expected_error"]
        else:
            raise RuntimeError("quota was not enforced")
        os.fsync(out.fileno())
        free = os.statvfs(root)
        assert free.f_bavail * free.f_frsize >= plan["minimum_free_bytes"]
        yield out, free.f_bavail * free.f_frsize
    filler.unlink()


def refuse_wal_write(f, plan, first, original):
    request = dict(id="quota", mode="mission", recipe="one", max_requests=40, max_seconds=60)
    path = "/v1/configurations"
    expected = plan["wal"]
    with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        assert db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone()[0] == 0
    before = f.http("GET", "/health")["jobs"]
    with exhaust_blocks(f.root, plan):
        reply = f.http("POST", path, request, status=expected["while_full"])
        assert reply["error"] == expected["reason"]
    assert f.http("GET", "/health")["jobs"] - before == expected["admissions_while_full"]
    assert (first != f.mission("one", "before")) is expected["original_admission_changed"]
    assert (original != f.items(first)) is expected["original_receipt_changed"]
    f.http("POST", path, request, status=expected["after_release"])


def quota():
    plan = PLAN["quota"]
    assert os.getuid() == PLAN["service"]["uid"]
    assert any(
        row.split()[1:3] == ["/", plan["filesystem"]]
        for row in Path("/proc/mounts").read_text().splitlines()
    )
    with fixture(BINARY) as f:
        f.settings()
        f.free("one")
        state = f.root / "state"
        with f.running():
            first = f.mission("one", "before")
            f.reach(first, "completed")
            original = f.items(first)
            refuse_wal_write(f, plan, first, original)
        prior = f.root / "prior"
        assert (
            maintenance("audit", state)["checked_originals"]
            == plan["items_per_job"] * plan["before"]
        )
        digest = maintenance("backup", state, prior, "--apply")["sha256"]
        assert maintenance("verify", prior, digest)["sha256"] == digest
        # Leave enough blocks for staging, but fewer than the bytes to copy.
        (state / "payload").write_bytes(bytes(1 << 20))
        with exhaust_blocks(f.root, plan) as (out, available):
            out.truncate(out.tell() - (64 << 10))
            target = f.root / "next"
            stopped = subprocess.run(
                [BINARY, "maintenance", "backup", state, target, "--apply"], capture_output=True
            )
            assert stopped.returncode > 0 and not target.exists()
            assert not list(f.root.glob(".ghimera-snapshot-*"))
            assert maintenance("verify", prior, digest)["sha256"] == digest
        assert (
            maintenance("backup", state, target, "--apply")["sha256"]
            == maintenance("audit", state)["sha256"]
        )
        with f.running():
            assert f.mission("one", "before") == first and f.items(first) == original
            second = f.mission("one", "after")
            f.reach(second, "completed")
            assert second == f.mission("one", "after")
            f.items(second)
        jobs = {key["id"]: "one" for key in [first, second]}
        assert len(jobs) == plan["after"]
        return dict(
            hard_limit_kib=plan["hard_limit_kib"],
            errno="EDQUOT",
            free_bytes=available,
            wal=plan["wal"],
            prior_verified=True,
            records=verify_items(state, jobs, plan),
        )


def power(first_boot):
    plan = PLAN["power"]
    f = Fixture(BINARY, Path("/tmp/fixture"))
    f.settings('[recovery]\non_restart="continue"\nmax_attempts=1\n')
    f.free("one")
    if not first_boot:
        f.free("two")
    with f.running():
        proof = None
        jobs = {}
        attempts = []
        for key, site in zip(plan["keys"], plan["expected_sites"], strict=True):
            job = f.mission(site, key)
            jobs[job["id"]] = site
            if first_boot and key == "interrupted":
                assert proof and len(jobs) == plan["admissions"]
                f.began(site)
                print("GHIMERA_CUT", json.dumps(dict(jobs=jobs, first_receipt=proof)), flush=True)
                time.sleep(90)
                raise RuntimeError("host missed cut point")
            status = f.reach(job, "completed")
            attempts.append(status.get("recovery_attempts", 0))
            receipt = f.items(job)
            if key == "settled":
                proof = hashlib.sha256(json.dumps(receipt, sort_keys=True).encode()).hexdigest()
        assert f.http("GET", "/health")["jobs"] == len(jobs) == plan["admissions"]
        assert proof and attempts == plan["recovery_attempts"]
    return dict(
        jobs=jobs,
        first_receipt=proof,
        recoveries=attempts,
        records=verify_items(f.root / "state", jobs, plan),
    )


def relocation_executor(source):
    for key in ["current", "snapshot"]:
        (source / key).rename(Path("/") / key)

    def execute(*args, witness=False, refuse=False):
        if not witness:
            assert not Path("/current").exists() and not Path("/snapshot").exists()
        result = subprocess.run(
            [BINARY, *args],
            capture_output=True,
            timeout=120,
            env=dict(os.environ, GHIMERA_ARTIFACT_STORE="/vault/copy/originals"),
        )
        output = checked_output(result, refuse)
        if witness and "--apply" in args:
            for name in ("current", "snapshot"):
                (Path("/") / name).rename(source / name)
        return output

    return execute


def relocation():
    review = json.loads(Path("/transfer/review.json").read_text())
    vault = Path("/vault")
    vault.mkdir(mode=0o700)
    execute = relocation_executor(Path("/transfer"))
    stale = maintenance(
        "bundle",
        "restore",
        "/transfer/older",
        "/vault/copy",
        review["older"],
        "--current",
        "/current",
    )
    assert not stale["current_matches"] and "review_digest" not in stale
    assert not Path("/vault/copy").exists()

    checked = restore_and_check(
        execute, vault, Path(BINARY), review["digest"], review["study"], True
    )
    return dict(checked, stale_refused=True, digest=review["digest"])


def transferred():
    plan = json.loads(
        (Path(__file__).parent / "fixtures/resilience-guest-transfer.json").read_bytes()
    )
    root = Path("/history")
    reviews = {
        kind: json.loads((root / kind / "review.json").read_bytes()) for kind in EXPECTED["sources"]
    }
    assert {review["producer"] for review in reviews.values()} == {plan["producer"]}
    assert len({review["binary_sha256"] for review in reviews.values()}) == 1

    # The two indexes refer to the same captures. Their independent authority,
    # admission history, locations and receipts must still be distinguished.
    vault = Path("/vault")
    vault.mkdir(mode=0o700)
    peer = maintenance(
        "bundle",
        "restore",
        root / "cdx/snapshot",
        vault / "copy",
        reviews["cdx"]["proof"]["snapshot_sha256"],
        "--current",
        root / "cdxj/current",
    )
    assert not peer["current_matches"] and peer.get("refusal") == "current_state_diverged"
    assert "review_digest" not in peer and not (vault / "copy").exists()

    def replay(source, kind, digest):
        execute = relocation_executor(source)
        result = verify_history(execute, vault / "copy", digest, kind)
        (vault / "copy").rename(vault / kind)
        return result

    for proof in check_transfer(root, replay):
        print(json.dumps(proof), flush=True)
    return dict(peer_refused=True, producer=plan["producer"], consumer=os.uname().machine)


def service():
    plan = PLAN["service"]
    assert (
        len(tomllib.loads(Path("/etc/ghimera/decisions.toml").read_text())["decision"])
        == plan["granted_hosts"]
    )
    unit = "ghimera.service"

    def show(*names):
        keys = [f"--property={n}" for n in names]
        output = subprocess.check_output(["systemctl", "show", unit, *keys], text=True)
        return dict(line.split("=", 1) for line in output.splitlines())

    def ready():
        info = show("MainPID", "ActiveState", "NRestarts")
        return info if info.get("ActiveState") == "active" and int(info["MainPID"]) > 1 else None

    def api(path, *args):
        command = [
            BINARY,
            "profiles",
            "api",
            "/run/ghimera/api.sock",
            "/v1/operations" + path,
            *args,
        ]
        return json.loads(
            subprocess.check_output(command, user=plan["uid"], group=plan["group"], extra_groups=[])
        )

    def inspect(status):
        pid = status["MainPID"]
        socket = Path("/run/ghimera/api.sock")
        wait_until(socket.exists, bool, timeout=15)
        result = api("")
        assert result["scheduler"]["limits"]["max_active"] == plan["active_limit"]
        assert len(result["active"]) == plan["automatic_jobs"]
        assert Path(f"/proc/{pid}").stat().st_uid == plan["uid"]
        for folder in (socket.parent, Path("/var/lib/ghimera")):
            meta = folder.stat()
            assert (
                meta.st_uid == plan["uid"]
                and meta.st_gid == plan["group"]
                and meta.st_mode & 0o777 == 0o700
            )
        cgroup = Path("/sys/fs/cgroup/system.slice") / unit
        assert int((cgroup / "memory.max").read_text()) == plan["memory_max"]
        assert int((cgroup / "memory.high").read_text()) == 384 * 1024 * 1024
        assert int((cgroup / "pids.max").read_text()) == plan["tasks_max"]
        limit, period = map(int, (cgroup / "cpu.max").read_text().split())
        assert limit * 1000000 == plan["cpu_quota_microseconds"] * period
        security = Path(f"/proc/{pid}/status").read_text()
        assert "NoNewPrivs:\t1" in security and "CapBnd:\t0000000000000000" in security
        assert "Umask:\t0077" in security

    first = wait_until(ready, bool, timeout=30)
    inspect(first)
    subprocess.run(["systemctl", "kill", "--kill-whom=main", "--signal=KILL", unit], check=True)
    second = wait_until(ready, lambda v: v and v["MainPID"] != first["MainPID"], timeout=40)
    assert int(first["NRestarts"]) == 0
    assert int(second["NRestarts"]) == plan["auto_restarts"]
    inspect(second)
    assert api("/drain", "{}")["draining"]
    subprocess.run(["systemctl", "stop", unit], check=True, timeout=90)
    final = show("ActiveState", "ExecMainStatus")
    assert (
        final["ActiveState"] == "inactive"
        and int(final["ExecMainStatus"]) == plan["expected_shutdown_status"]
    )
    return dict(plan, verified=True)


if __name__ == "__main__":
    mode = sys.argv[1] if len(sys.argv) == 2 else ""
    if (
        not __debug__
        or os.uname().machine != PLAN["guest"]
        or f"testmode={mode}" not in Path("/proc/cmdline").read_text().split()
        or not Path("/dev/vda").is_block_device()
        or os.listdir("/sys/class/net") != ["lo"]
    ):
        raise SystemExit("use the dedicated offline qualification guest")
    if mode == "relocation":
        result = relocation()
    elif mode == "transferred":
        result = transferred()
    elif mode == "quota_evidence":
        import guest_quota

        result = guest_quota.run(BINARY, exhaust_blocks)
    elif mode == "quota":
        result = quota()
    elif mode in {"cut", "resume"}:
        result = power(mode == "cut")
    elif mode == "systemd":
        import guest_units

        result = service()
        result["instance"] = guest_units.check()
    else:
        raise SystemExit("unexpected guest mode")
    print("GHIMERA_VERIFIED", json.dumps(dict(mode=mode, **result)), flush=True)
