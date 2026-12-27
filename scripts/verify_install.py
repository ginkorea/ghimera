"""Verify a staged package and optionally rehearse a rollback or run in an isolated image."""

import argparse
import contextlib
import errno
import json
import os
import resource
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "native/tests"))
from test_service_command import fixture, request, wait_until  # noqa: E402


@contextlib.contextmanager
def fill(path, size):
    # Refuse to allocate on anything other than the tiny disposable mounts.
    info = os.statvfs(path)
    if info.f_blocks * info.f_frsize != size or not os.path.ismount(path):
        raise RuntimeError("use scripts/check-storage-pressure.sh")
    with (path / "load").open("xb", buffering=0) as file:
        # Reserve the bulk before the probe. Copying hundreds of MiB here
        # can race the two-second synthetic provider deadline in a VM.
        space = os.statvfs(path)
        if space.f_bavail:
            try:
                os.posix_fallocate(file.fileno(), 0, space.f_bavail * space.f_frsize)
                file.seek(0, os.SEEK_END)
            except OSError as exc:
                if exc.errno not in (errno.ENOSPC, errno.EOPNOTSUPP):
                    raise
        try:
            for _ in range(1 + size // 65536):
                file.write(bytes(65536))
        except OSError as exc:
            if exc.errno != errno.ENOSPC:
                raise
        else:
            raise RuntimeError("expected a full test filesystem")
        if os.statvfs(path).f_bavail:
            raise RuntimeError("the pressure mount has free blocks after ENOSPC")
        try:
            yield
        finally:
            (path / "load").unlink()


def verify_exhausted_preview(binary, root, env):
    # Leave room for a temporary directory but not the complete saved page.
    scratch = Path(env["TMPDIR"])
    url = "https://one.test/start"
    config = root / "preview.json"
    page = root / "preview.html"
    settings = json.loads(
        subprocess.check_output([binary, "profiles", "init", "one", url], env=env)
    )
    settings["sites"]["one"]["extraction"] = {"body": ["article"]}
    config.write_text(json.dumps(settings))
    page.write_text("<!--" + "x" * 131072 + "--><article>Temporary test</article>")
    args = [binary, "try", config, "--profile", "monitor", "--json", "--page", f"{url}={page}"]
    with fill(scratch, 4 << 20):
        load = scratch / "load"
        os.truncate(load, load.stat().st_size - (64 << 10))
        info = os.statvfs(scratch)
        assert 0 < info.f_bavail * info.f_frsize < page.stat().st_size
        failed = subprocess.run(args, env=env, capture_output=True, timeout=20)
        assert json.loads(failed.stdout) == dict(
            detail="collector storage full", event="error", what="try"
        )
        assert failed.returncode > 0 and list(scratch.iterdir()) == [load]
        assert os.statvfs(scratch).f_bavail == info.f_bavail
    preview = json.loads(subprocess.check_output(args, env=env, timeout=20))
    (item,) = preview["items"]
    assert item["text"] == "Temporary test" and item["version"] == 1
    assert not list(scratch.iterdir())
    print("temporary preview short write recovered")


def verify(stage, previous, pressure=False, *, program=None):
    binary = program or stage / "bin/ghimera-native"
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

        if pressure:
            assert not previous
            clean["TMPDIR"] = "/scratch"
            verify_exhausted_preview(binary, f.root, clean)
            local = f.root / "floors"
            local.write_text(
                service[1]
                .read_text()
                .replace(
                    "min_free_bytes = 536870912",
                    "min_free_bytes = 1048576\nmin_temp_free_bytes = 1048576",
                )
            )
            service[1] = local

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
            if pressure:

                def expect_refusal(reason):
                    report = request(f.sock, "operations")
                    assert report["scheduler"]["pressure_reason"] == reason
                    assert report["alerts"][0]["reason"] == reason
                    refused = request(
                        f.sock,
                        "collections",
                        dict(
                            configuration_id="first",
                            revision=original[0]["revision"],
                            idempotency_key=reason,
                        ),
                        409,
                    )
                    assert refused["error"] == reason, refused

                def recovered(reason):
                    assert not request(f.sock, "operations")["scheduler"]["pressure_reason"]
                    assert collect(reason) == collect(reason)
                    print(f"{reason} recovered")

                for mount, size, reason in (
                    ("/scratch", 4 << 20, "temporary_storage_pressure"),
                    ("/tmp", 32 << 20, "storage_pressure"),
                ):
                    with fill(Path(mount), size):
                        expect_refusal(reason)
                    recovered(reason)
                for mount, setting, reason in (
                    ("/scratch", "min_temp_free_inodes", "temporary_inode_pressure"),
                    ("/tmp", "min_free_inodes", "inode_pressure"),
                ):
                    scheduler = request(f.sock, "operations")["scheduler"]
                    remaining = os.statvfs(mount).f_favail
                    assert remaining > 8192
                    tight = request(
                        f.sock,
                        "operations/limits",
                        dict(
                            revision=scheduler["revision"],
                            limits={**scheduler["limits"], setting: remaining - 32},
                        ),
                    )
                    assert not tight["pressure_reason"]
                    with tempfile.TemporaryDirectory(dir=mount) as small:
                        for n in range(64):
                            (Path(small) / str(n)).touch()
                        expect_refusal(reason)
                    request(
                        f.sock,
                        "operations/limits",
                        dict(
                            revision=tight["revision"],
                            limits=scheduler["limits"],
                        ),
                    )
                    recovered(reason)
        if pressure:
            # Leave space to create the staging tree, then force a short copy.
            with (state / "payload").open("xb") as payload:
                payload.write(bytes(2 << 20))
            snapshots = Path("/snapshots")
            failed_copy = subprocess.run(
                [binary, "maintenance", "backup", state, snapshots / "copy", "--apply"],
                env=clean,
                capture_output=True,
                timeout=30,
            )
            assert failed_copy.returncode > 0 and not list(snapshots.iterdir()), failed_copy
            print("full snapshot volume left no partial copy")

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
    parser.add_argument("--pressure", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    verify(args.stage.resolve(), args.previous, args.pressure)
