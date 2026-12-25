"""Verify a staged package without Python on the service PATH and optionally rehearse a rollback."""

import argparse
import contextlib
import json
import os
import resource
import signal
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native/tests"))
from test_service_command import fixture, request, wait_until  # noqa: E402


def verify(stage, previous):
    binary = stage / "bin/ghimera-native"
    subprocess.run(["sha256sum", "--check", "SHA256SUMS"], check=True, cwd=stage)
    clean = {"PATH": "/no-programs", "LANG": "C.UTF-8"}
    with fixture(str(binary)) as f:
        state = f.root / "state"
        specs = f.root / "specs"
        specs.mkdir()
        file = specs / "one.toml"
        file.write_text(
            (f.root / "one.toml").read_text().replace("render_html = true", "render_html = false")
        )
        policy = [
            "--decisions",
            f.root / "decisions.toml",
            "--allow-sources",
            "outlet_fetch",
            "--specs",
            specs,
        ]
        service = ["--service", stage / "deploy/service.toml"]

        def run(*args):
            return json.loads(subprocess.check_output([binary, *args], env=clean))

        for settings in ("service", "server"):
            run("preflight", *policy, "--service", stage / f"deploy/{settings}.toml")

        @contextlib.contextmanager
        def running(program, current, *, empty=False):
            args = [
                program,
                "api",
                "--socket",
                f.sock,
                "--state",
                state,
                "--out",
                state / "out",
                "--replay",
                f.root,
                *policy,
            ]
            if empty:
                blank = f.root / "empty"
                blank.mkdir()
                args = [
                    program,
                    "api",
                    "--socket",
                    f.sock,
                    "--state",
                    f.root / "idle",
                    "--out",
                    f.root / "idle/out",
                    "--specs",
                    blank,
                    "--allow-sources",
                    "web_news",
                    "--decisions",
                    stage / "deploy/decisions.toml",
                ]
            if current:
                args.extend(service)
            proc = subprocess.Popen(
                args,
                env=clean if current else dict(os.environ, PATH="/no-programs"),
                stdout=subprocess.PIPE,
                text=True,
            )
            try:
                wait_until(
                    lambda: request(f.sock, "operations"),
                    lambda op: op["schema"] == "ghimera.operations/1",
                )
                if current:
                    status = request(f.sock, "operations")
                    assert (
                        status["scheduler"]["limits"]["max_active"] == 2 and "address" not in status
                    )
                yield
            finally:
                proc.terminate()
                assert proc.wait(timeout=30) == 0

        def collect(key):
            config = request(
                f.sock,
                "configurations",
                dict(id="first", mode="mission", recipe="one", max_requests=50, max_seconds=60),
                201,
            )
            mission = request(
                f.sock,
                "collections",
                dict(configuration_id="first", revision=config["revision"], idempotency_key=key),
                202,
            )
            route = "collections/" + mission["id"]
            wait_until(lambda: request(f.sock, route), lambda m: m["state"] == "completed")
            (row,) = request(f.sock, route + "/runs")["items"]
            receipt = request(f.sock, route + "/runs/" + row["id"])["receipt"]
            assert receipt["feed"]["written"] == 2, receipt
            return mission, receipt

        with running(binary, True, empty=True):
            assert not request(f.sock, "operations")["active"]
        with running(previous or binary, not previous):
            original = collect("before")

        # Force an actual failed write after staging starts. The original must
        # still pass audit and the destination must remain unpublished.
        def limit_writes():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (4096, 4096))

        backup = f.root / "backup"
        failed = subprocess.run(
            [binary, "maintenance", "backup", state, backup, "--apply"],
            env=clean,
            preexec_fn=limit_writes,
            capture_output=True,
            timeout=30,
        )
        assert failed.returncode > 0 and not backup.exists()
        assert not list(f.root.glob(".ghimera-snapshot-*"))
        assert run("maintenance", "audit", state)["database"] == "ok"
        digest = run("maintenance", "backup", state, backup, "--apply")["sha256"]
        run("maintenance", "verify", backup, digest)
        with running(binary, True):
            assert collect("before") == original
            assert collect("after")[0]["id"] != original[0]["id"]
        # The post-snapshot synthetic job has no external effects. Preserve the
        # upgraded tree separately before switching back to the old checkpoint.
        state.rename(f.root / "upgraded")
        preview = run(
            "maintenance", "restore", backup, state, digest, "--current", f.root / "upgraded"
        )
        assert not preview["current_matches"] and "review_digest" not in preview
        # Only the synthetic local "after" job differs. Rehearse disaster
        # recovery without a current-state witness after accounting for it.
        restore = ("maintenance", "restore", backup, state, digest)
        review = run(*restore)["review_digest"]
        run(*restore, "--reconciled", review, "--apply")
        with running(previous or binary, not previous):
            assert collect("before") == original
        print(json.dumps({"native_only": True, "restored": True, "previous_build": bool(previous)}))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("--previous", type=Path)
    args = parser.parse_args()
    verify(args.stage.resolve(), args.previous)
