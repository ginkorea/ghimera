"""Exercise the installed recovery CLI in fresh Linux mount and network namespaces."""

import hashlib
import json
import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path


@contextmanager
def isolated(binary, current, archive, *, alternate=None, tracer=None, vault=None):
    """Expose only a fenced witness during restore, then remove it for replay."""
    if alternate:
        target, emulator, sysroot = (x.resolve(strict=True) for x in alternate)
        mounts = [
            "--ro-bind",
            emulator,
            "/emulator",
            "--ro-bind",
            sysroot,
            "/runtime",
            "--ro-bind",
            target,
            "/collector",
        ]
        command = ["/emulator", "-L", "/runtime", "/collector"]
    else:
        target = Path(binary)
        stage = target.parents[1]
        assert target == stage / "bin/ghimera-native", "use a staged package"
        mounts = [
            "--ro-bind",
            "/usr",
            "/usr",
            "--ro-bind",
            "/lib",
            "/lib",
            "--ro-bind-try",
            "/lib64",
            "/lib64",
            "--ro-bind",
            stage,
            "/stage",
        ]
        command = ["/stage/bin/ghimera-native"]

    with tempfile.TemporaryDirectory(dir=current.parent) as scratch:
        if tracer:
            assert not alternate
            mounts.extend(["--ro-bind", tracer.resolve(strict=True), "/trace"])
            command = [
                "/trace",
                "-fqq",
                "-c",
                "-e",
                "trace=%network",
                "-o",
                "/vault/network.stats",
                *command,
            ]

        def execute(*args, witness=False, refuse=False):
            sources = []
            if witness and vault:
                sources = ["--bind", vault, vault, "--ro-bind", archive, "/snapshot"]
            elif witness:
                lock = "state/native-writer.lock"
                sources = [
                    "--ro-bind",
                    current,
                    "/current",
                    "--bind",
                    current / lock,
                    "/current/" + lock,
                    "--ro-bind",
                    archive,
                    "/snapshot",
                ]
            result = subprocess.run(
                [
                    "bwrap",
                    "--unshare-all",
                    "--die-with-parent",
                    "--new-session",
                    "--clearenv",
                    "--proc",
                    "/proc",
                    "--dev",
                    "/dev",
                    "--tmpfs",
                    "/tmp",
                    "--bind",
                    scratch,
                    "/vault",
                    "--chdir",
                    "/vault",
                    "--setenv",
                    "GHIMERA_ARTIFACT_STORE",
                    "/vault/copy/originals",
                    *mounts,
                    *sources,
                    *command,
                    *args,
                ],
                timeout=90,
                capture_output=True,
            )

            output = checked_output(result, refuse)
            if tracer:
                # strace -c stores only system call totals, never arguments.
                counts = Path(scratch) / "network.stats"
                assert not counts.read_bytes(), "offline verification used a network syscall"
                counts.unlink()
            return output

        yield execute, Path(scratch), target


def verify_offline(binary, current, archive, digest, run_id, alternate=None):
    with isolated(binary, current, archive, alternate=alternate) as (execute, scratch, target):
        return restore_and_check(execute, scratch, target, digest, run_id, bool(alternate))


def checked_output(result, refuse):
    if refuse:
        assert result.returncode == 1, result.returncode
        assert b"delegated source, scope or receipt" in result.stdout, result.stdout
    else:
        assert result.returncode == 0, (
            result.returncode,
            result.stderr[:500],
            result.stdout[:500],
        )
    return result.stdout


def restore_snapshot(execute, digest, proof=None):
    restore = (
        "maintenance",
        "bundle",
        "restore",
        "/snapshot",
        "/vault/copy",
        digest,
        *(("--witness", *proof) if proof else ("--current", "/current")),
    )
    preview = json.loads(execute(*restore, witness=True))
    assert preview["current_matches"] and not preview["applied"]
    applied = json.loads(
        execute(*restore, "--reconciled", preview["review_digest"], "--apply", witness=True)
    )
    assert applied["applied"] and applied["sha256"] == digest
    if proof:
        assert applied["witness"]["state"] == "consumed"
    return json.loads(execute("maintenance", "bundle", "audit", "/vault/copy"))


def check_command(run_id):
    return (
        "research",
        "--bindings",
        "/vault/copy/authority/bindings.json",
        "--check",
        f"/vault/copy/research/{run_id}.output",
        "--with-records",
        "--journal-directory",
        "/vault/copy/runs",
    )


def restore_and_check(execute, scratch, target, digest, run_id, emulated):
    audit = restore_snapshot(execute, digest)
    assert audit["checked_research_archives"] == 1 and audit["checked_batches"] == 2
    assert audit["original_references"] == 2 and audit["private_objects"] == 1
    assert not audit["pending_deliveries"]
    replay = check_command(run_id)
    execute(*replay)
    (original,) = (scratch / "copy/originals").iterdir()
    with original.open("r+b") as stream:
        old = stream.read(1)
        stream.seek(0)
        stream.write(bytes([old[0] ^ 1]))
        stream.flush()
        execute(*replay, refuse=True)
        stream.seek(0)
        stream.write(old)
    execute(*replay)
    return dict(
        binary_sha256=hashlib.sha256(target.read_bytes()).hexdigest(),
        emulated=emulated,
        checked_batches=audit["checked_batches"],
        checked_archives=audit["checked_research_archives"],
        references=audit["original_references"],
        substitution_refused=True,
    )
