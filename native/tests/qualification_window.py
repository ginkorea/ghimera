"""Rehearse the release trial on a disposable package, real services and synthetic inputs."""

import argparse
import contextlib
import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path

from control_delegation import setup
from control_fixtures import request, wait_until
from control_resilience import fenced
from portable_research import assess, native_service, publish
from portable_trial import grant, policy, write_policy
from test_service_command import TOKEN, research_fixture


def digest(data):
    return hashlib.sha256(data).hexdigest()


def checked(output):
    assert TOKEN.encode() not in output
    assert b".test" not in output and b"/tmp/" not in output
    assert b"localhost" not in output and b"private-source" not in output
    return json.loads(output)


def command(binary, *args, refuse=False):
    proc = subprocess.run(
        [binary, "qualification", *args], timeout=30, capture_output=True, check=False
    )
    assert proc.returncode == int(refuse) and not proc.stderr, proc
    return checked(proc.stdout)


def configure(f, server, base):
    catalog, file, options = setup(f, server, base)
    server.assess = assess
    del catalog["delegations"]
    catalog["profiles"] = {"study": catalog["profiles"]["study"]}
    catalog["sites"] = {"direct": catalog["sites"]["direct"]}
    file.write_text(json.dumps(catalog))
    recipe = file.parents[1] / "one.toml"
    recipe.write_text((f.root / "one.toml").read_text().replace("render_html = true", ""))
    target = f.root / "private-source"
    target.mkdir(mode=0o700)
    with native_service(f, options):
        study = request(f.sock, "profiles/study")
    watch = publish(f.binary, "watch", recipe)
    mission = dict(watch, mode="mission")
    mission.pop("subject")
    research = dict(mode="research", source="research", revision=study["publication_revision"])
    config = f.root / "publication.json"
    data = policy(
        f.root,
        "edge",
        [dict(id="receiver", directory=str(target))],
        [
            grant(watch, "receiver"),
            grant(mission, "receiver"),
            grant(research, "receiver", protected_data=True),
        ],
        poll_seconds=1,
        wake_on_write=True,
        research=str(f.root / "research"),
    )
    write_policy(config, data)
    review = publish(f.binary, "prepare", config)
    publish(f.binary, "approve", config, review["review_sha256"])
    inputs = [
        file,
        recipe,
        *(f.root / name for name in ("decisions.toml", "service.settings", "research.recipe")),
    ]
    return (
        study,
        config,
        (*options, "--raw-store", "--publication", config),
        inputs,
        target / "portable/v1/edge/receiver",
    )


def issue(f, study, after):
    config = request(f.sock, "configurations", dict(id="watch", mode="standing", recipe="one"), 201)
    request(
        f.sock,
        "collections",
        dict(
            configuration_id="watch",
            revision=config["revision"],
            idempotency_key="watch",
            run_now=True,
        ),
        202,
    )
    f.reach(f.mission("one"), "completed")
    wait_until(after, bool)
    job = request(
        f.sock,
        "profiles/study/start",
        dict(revision=study["revision"], idempotency_key="research"),
        202,
    )
    wait_until(
        lambda: f.http("GET", "/runs/" + job["run_id"]),
        lambda r: r["phase"] == "completed",
        timeout=35,
    )

    def settled(result):
        p = result["publication"]
        return result["activity"]["standing"]["completed"] == 1 and p["queues_empty"]

    wait_until(lambda: request(f.sock, "operations"), settled)
    assert request(f.sock, "operations/drain", {})["draining"]


@contextlib.contextmanager
def running(*args):
    with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=15)


def altered_series(rows):
    """Recalculate framing so verification must also check the observations."""
    series = bytearray()
    previous = ""
    for row in rows:
        row["previous_sha256"] = previous
        payload = json.dumps(row, separators=(",", ":")).encode() + b"\n"
        previous = digest(payload)
        series.extend(payload)
    return series


def negative_checks(binary, profile, token, log, sha, stream, root):
    data = log.read_bytes()
    assert all(
        checked(line)["schema"] == "ghimera.qualification-sample/1" for line in data.splitlines()
    )
    failed = []

    def refuse(reason, path=log, expected=sha):
        result = command(binary, "verify", profile, token, path, expected, refuse=True)
        assert result["reason"] == reason, (reason, result)
        failed.append(reason)

    refuse("log_digest_mismatch", expected="0" * 64)
    cases = [
        ("broken_sequence", lambda rows: rows.pop(1)),
        ("joined_runs", lambda rows: rows[1].update(session="7" * 64)),
        ("sample_gap", lambda rows: rows[2].update(boot_ms=rows[2]["boot_ms"] + 5000)),
        ("changed_plan", lambda rows: rows[0]["plan"]["build"].update(binary_sha256="4" * 64)),
        ("incomplete_log", lambda rows: rows.pop()),
        ("reserve_breached", lambda rows: rows[1]["sample"]["storage"].update(free_bytes=0)),
        ("counter_regressed", lambda rows: rows[-1]["sample"]["collector"].update(wchar=0)),
    ]
    if os.statvfs(root).f_files:
        cases.append(
            ("reserve_breached", lambda rows: rows[1]["sample"]["storage"].update(free_inodes=0))
        )
    for reason, change in cases:
        rows = [json.loads(line) for line in data.splitlines()]
        change(rows)
        altered = altered_series(rows)
        path = log.parent / reason
        path.write_bytes(altered)
        refuse(reason, path, digest(altered))
    # Corruption on the receiving system must fail with the genuine sealed log.
    member = sorted((stream / "complete").glob("*.json"))[1]
    wire = member.read_bytes()
    try:
        member.write_bytes(wire[:-2])
        refuse("recipient_verification_failed")
    finally:
        member.write_bytes(wire)
    # Even a consistent last head cannot cover a false intermediate readback.
    rows = [json.loads(line) for line in data.splitlines()]
    found = False
    for row in rows:
        for tip in row["sample"]["streams"].values():
            if tip["through"] == 2:
                tip["last_manifest_sha256"] = "7" * 64
                found = True
    assert found
    path = log.parent / "wrong-intermediate"
    path.write_bytes(altered_series(rows))
    refuse("recipient_checkpoint_mismatch", path, digest(path.read_bytes()))
    # A valid earlier or later local database cannot replace the recorded stream.
    rows = [json.loads(line) for line in data.splitlines()]
    for row in rows:
        for tip in row["sample"]["streams"].values():
            if tip["through"] == 3:
                tip["last_manifest_sha256"] = "6" * 64
    path = log.parent / "wrong-head"
    path.write_bytes(altered_series(rows))
    refuse("incomplete_local_audit", path, digest(path.read_bytes()))
    approval = root / "state/.ghimera-grants"
    wire = approval.read_bytes()
    try:
        approval.write_bytes(b"{}")
        refuse("changed_authorization")
    finally:
        approval.write_bytes(wire)
    return failed


def check_build(package, binary, profile, plan, token):
    # Use a private copy. Never modify the tested package.
    copy = profile.parent / "other-package"
    shutil.copytree(package, copy)
    settings = profile.parent / "other.json"
    write_policy(settings, dict(plan, package=str(copy)))
    refused = command(binary, "plan", settings, refuse=True)
    assert refused["reason"] == "wrong_verifier_build"
    moved = copy / "bin/ghimera-native"
    refused = command(moved, "plan", settings, refuse=True)
    assert refused["reason"] == "changed_running_build"
    (copy / "deploy/service.toml").write_text("changed")
    refused = command(moved, "plan", settings, refuse=True)
    assert refused["reason"] == "changed_package_member"
    changed = dict(plan, seconds=plan["seconds"] * 2)
    write_policy(settings, changed)
    path = profile.parent / "never"
    refused = command(binary, "record", settings, token, path, refuse=True)
    assert refused["reason"] == "changed_plan" and not path.exists()
    write_policy(settings, dict(plan, kind="live"))
    assert not command(binary, "plan", settings, refuse=True)["ok"]


def trial(package, *, late=False):
    binary = str(package / "bin/ghimera-native")
    with research_fixture(binary) as (f, server, base):
        study, config, options, inputs, stream = configure(f, server, base)
        profile = f.root / "trial.json"
        log = f.root / "samples"
        with native_service(f, options), running(binary, "publish", "serve", config) as worker:
            example = Path(__file__).resolve().parents[2] / "examples/qualification-window.json"
            plan = json.loads(example.read_bytes())
            plan.update(
                package=str(package),
                artifact=str(package) + ".tar.gz",
                socket=str(f.sock),
                bundle=str(f.root / "installation"),
                publisher_pid=worker.pid,
                reserve_bytes=1 << 20,
                reserve_inodes=16,
                inputs=list(map(str, inputs)),
                publication=str(config),
                recipients=dict(receiver=str(stream)),
            )
            if late:
                plan.update(seconds=5, load_period_seconds=5)
            write_policy(profile, plan)
            approval = command(binary, "plan", profile)
            token = approval["plan_sha256"]
            if not late:
                check_build(package, binary, profile, plan, token)
            with running(binary, "qualification", "record", profile, token, log) as observer:
                wait_until(lambda: log.exists() or observer.poll() is not None, bool)
                if not log.exists():
                    raise AssertionError(observer.communicate())
                # Separate the first two deliveries from the last to verify an
                # intermediate head. In the late case research starts in drain.
                target = plan["seconds"] + 1 if late else 3
                issue(f, study, lambda: log.read_bytes().count(b"\n") >= target)
                output, err = observer.communicate(timeout=45)
                assert observer.returncode == 0 and not err, (output, err)
                capture = checked(output)
                assert capture["samples"] >= plan["seconds"] + 1
            assert worker.poll() is None
        server.shutdown()
        modes = [
            json.loads(p.read_bytes())["mode"] for p in sorted((stream / "complete").glob("*.json"))
        ]
        assert sorted(modes) == ["mission", "research", "standing"], modes
        counts = [
            sum(t["through"] for t in json.loads(row)["sample"]["streams"].values())
            for row in log.read_bytes().splitlines()
        ]
        assert counts[plan["seconds"]] == (2 if late else 3), counts
        sha = capture["log_sha256"]
        assert digest(log.read_bytes()) == sha
        assert capture["recorder"]["wchar"] >= capture["log_bytes"] == log.stat().st_size
        assert capture["recorder"]["peak_rss_kib"] > 0
        with fenced(f) as root:
            report = command(binary, "verify", profile, token, log, sha, refuse=late)
            if late:
                assert report["reason"] == "insufficient_load", report
                return report
            assert report["kind"] == "rehearsal" and not report["physical_pass"]
            assert not report["deployment_approved"] and report["unobserved_editions"] == "unknown"
            assert report["recipient"]["least_verified_in_period"] == plan["minimum"]
            assert report["audit"]["checked_local"] == 3
            modes = report["recipient"]["modes"]
            assert sum(v["records"] for v in modes.values()) == 5
            assert sum(v["originals"] for v in modes.values()) == 5
            assert modes["research"]["citations"] == 3
            refused = negative_checks(binary, profile, token, log, sha, stream, root)
            assert command(binary, "verify", profile, token, log, sha) == report
            return dict(verified=report, capture=capture, refused=refused)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    os.umask(0o077)
    print(json.dumps(trial(args.package.resolve(), late=True)), flush=True)
    print(json.dumps(trial(args.package.resolve())))
