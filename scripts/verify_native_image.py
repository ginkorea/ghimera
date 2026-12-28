"""Run installed binaries inside a minimal Linux root. The driver and fixtures stay outside."""

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE / "native/tests"))

import archive_trial  # noqa: E402
import portable_archive  # noqa: E402
import portable_mixed as upgrade  # noqa: E402
import portable_research as study  # noqa: E402
import portable_s3  # noqa: E402
import portable_service  # noqa: E402
import portable_trial  # noqa: E402
import verify_install  # noqa: E402

EXEC = "bin/ghimera-native"


def libraries(stage, runtime=None):
    target = stage
    command = []
    if runtime:
        # Resolve the target ABI in its own trusted, same-architecture distribution.
        target = Path("/tmp/ghimera")
        command = [
            "bwrap",
            "--unshare-all",
            "--die-with-parent",
            "--new-session",
            "--ro-bind",
            runtime,
            "/",
            "--dev",
            "/dev",
            "--proc",
            "/proc",
            "--tmpfs",
            "/tmp",
            "--ro-bind",
            stage,
            target,
            "--chdir",
            "/tmp",
            "--",
        ]
    report = subprocess.check_output(
        [*command, "ldd", target / EXEC], text=True, env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"}
    )
    assert "not found" not in report and "python" not in report.lower(), report
    paths = set()
    for line in report.splitlines():
        name = line.partition(" (")[0].strip().split(" => ")[-1]
        if name.startswith("linux-vdso"):
            continue
        path = Path(os.path.normpath(name))
        assert path.is_absolute(), line
        if path.is_relative_to(target):
            assert (stage / path.relative_to(target)).is_file(), line
            continue
        source = path
        if runtime:
            source = (runtime / path.relative_to("/")).resolve(strict=True)
            assert source.is_relative_to(runtime), line
        assert source.is_file(), line
        paths.add((source, path))
    assert paths
    return sorted(paths)


def launcher(host, stage, label, data, progress, runtime=None):
    """The outer relay exists so the harness can deliver TERM and KILL to each real container."""
    subprocess.run(["sha256sum", "--check", "SHA256SUMS", "--quiet"], cwd=stage, check=True)
    for f in stage.rglob("*"):
        assert not f.is_symlink()
        if f.is_file() and f.relative_to(stage).parts[0] != "deploy" and f.name != "SHA256SUMS":
            with f.open("rb") as inp:
                assert inp.read(4) == b"\x7fELF"
            assert "python" not in f.name.lower()
    paths = libraries(stage, runtime)
    launch = [
        str(Path(shutil.which("bwrap")).resolve()),
        "--unshare-all",
        "--as-pid-1",
        "--die-with-parent",
        "--new-session",
        "--clearenv",
        "--proc",
        "/proc",
        "--dev",
        "/dev",
        "--tmpfs",
        "/tmp",
        "--dir",
        "/etc",
        "--ro-bind",
        host / "hosts",
        "/etc/hosts",
        "--ro-bind",
        host / "nsswitch.conf",
        "/etc/nsswitch.conf",
        "--ro-bind",
        "/usr/share/zoneinfo",
        "/usr/share/zoneinfo",
        "--ro-bind",
        stage,
        stage,
    ]
    for source, path in paths:
        launch.extend(["--ro-bind", source, path])
    for folder in data:
        launch.extend(["--bind", folder, folder])
    launch.extend(
        [
            "--bind",
            progress,
            "/checks",
            "--chdir",
            "/tmp",
            "--setenv",
            "LANG",
            "C.UTF-8",
            "--setenv",
            "TZ",
            "UTC",
            "--setenv",
            "LD_DEBUG",
            "libs",
            "--setenv",
            "PATH",
            "/missing",
            "--setenv",
            "NO_PROXY",
            "*",
            "--setenv",
            "no_proxy",
            "*",
            "--remount-ro",
            "/",
        ]
    )
    wrapper = host / label
    # Environment values below are synthetic. The launcher has no general environment forwarding.
    content = (
        """#!/bin/bash
set -eu
base="""
        + shlex.quote(str(progress))
        + """
identity="$base/pid-$$"
args=()
if [[ "$1" == "api" || "$1" == "publish" && "$2" != "verify" && "$2" != "archive-verify" ]]; then
    args+=(--share-net)
fi
names=(GHN_FIXTURE_TOKEN GHN_FIXTURE_MODEL GHIMERA_TEST_API_KEY GHIMERA_STATE_PAGE_BYTES)
names+=(GHIMERA_OUTBOX_STORAGE GHIMERA_RECEIPT_STORAGE)
names+=(GHIMERA_JOURNAL_STORAGE GHIMERA_RESULT_STORAGE)
if [[ "${AWS_ACCESS_KEY_ID:-}" == synthetic-access ]]; then
    names+=(AWS_ACCESS_KEY_ID AWS_SECRET_ACCESS_KEY AWS_SESSION_TOKEN)
fi
for name in "${names[@]}"; do
    if [[ -v "$name" ]]; then
        args+=(--setenv "$name" "${!name}")
    fi
done
forward() {
    target=$(/usr/bin/sed -n 's/.*"child-pid": *\\([0-9]*\\).*/\\1/p' "$identity")
    [[ -z "$target" ]] || kill -TERM "$target" || true
}
trap forward TERM
"""
    )
    content += (
        shlex.join(map(str, launch))
        + ' --info-fd 3 --setenv LD_DEBUG_OUTPUT "/checks/ld-$$" "${args[@]}" -- '
        + shlex.quote(str(stage / EXEC))
        + """ "$@" 3>"$identity" &
child=$!
status=0
wait "$child" || status=$?
if [[ "$status" == "143" ]]; then
    wait "$child"
else
    exit "$status"
fi
"""
    )
    wrapper.write_text(content)
    wrapper.chmod(0o700)
    subprocess.run([wrapper, "version"], check=True, timeout=20)
    return wrapper, len(paths)


def qualify(stage, previous, first, second, full, archive=None, runtime=None):
    with (
        tempfile.TemporaryDirectory(prefix="gi-", dir=first) as primary,
        tempfile.TemporaryDirectory(prefix="gi-", dir=second) as secondary,
        tempfile.TemporaryDirectory(prefix="gi-host-", dir=second) as private,
    ):
        host = Path(private)
        (host / "hosts").write_text(
            "127.0.0.1 localhost localhost.localdomain\n::1 localhost localhost.localdomain\n"
        )
        (host / "nsswitch.conf").write_text("hosts: files\n")
        checks = host / "checks"
        checks.mkdir()
        volumes = (Path(primary), Path(secondary))
        candidate, libs = launcher(host, stage, "current", volumes, checks, runtime)
        older, _ = launcher(host, previous, "previous", volumes, checks)
        saved = tempfile.tempdir
        try:
            tempfile.tempdir = secondary
            verify_install.verify(stage, older, program=candidate)
            if not full:
                return
            mixed = upgrade.mixed(candidate, older, *volumes)
            portable_trial.watches.BINARY = candidate
            archives = []
            if archive == "enabled":
                archives = [
                    archive_trial.smoke(encoding, route)
                    for encoding in archive_trial.ARCHIVE["encodings"]
                    for route in ("recipient", "direct")
                ]
            elif archive == "absent":
                archive_trial.unavailable()
            private_controls = portable_archive.trial()
            portable_trial.request_scope()
            shared = portable_trial.shared(candidate)
            portable_service.watch_and_mission(candidate)
            shipping = portable_s3.s3(candidate, "/complete/")
            with tempfile.TemporaryDirectory() as dest:
                research = study.research(candidate, Path(dest))
        finally:
            tempfile.tempdir = saved
        processes = 0
        loaded = set()
        for log in checks.glob("ld-*"):
            text = log.read_text()
            assert "libpython" not in text.lower() and "python3" not in text.lower()
            processes += text.count("transferring control:")
            loaded.update(re.findall(r"calling init: (\S+)", text))
        assert processes > 60 and loaded
        return dict(
            schema="ghimera.linux-image-test/1",
            python_libraries=0,
            python_interpreters=0,
            stage_sha256=hashlib.sha256((stage / EXEC).read_bytes()).hexdigest(),
            previous_sha256=hashlib.sha256((previous / EXEC).read_bytes()).hexdigest(),
            mapped_host_libraries=libs,
            candidate_runtime="target-root" if runtime else "host",
            loaded_libraries=len(loaded),
            process_starts=processes,
            backup=True,
            rollback=True,
            archive_build=archive,
            archive_restores=archives,
            private_archive_refusals=private_controls,
            mixed=mixed,
            shared=shared,
            publication=shipping,
            research=research,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("previous", type=Path)
    parser.add_argument("--first", type=Path, default=Path.cwd())
    parser.add_argument(
        "--runtime-root", type=Path, help="trusted Linux sysroot for candidate libraries"
    )
    parser.add_argument("--second", type=Path, default=Path("/tmp"))
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--install-only", action="store_true")
    mode.add_argument("--archive", choices=("enabled", "absent"))
    args = parser.parse_args()
    if not __debug__:
        parser.error("verification requires Python assertions")
    result = qualify(
        args.stage.resolve(),
        args.previous.resolve(),
        args.first.resolve(),
        args.second.resolve(),
        not args.install_only,
        args.archive,
        args.runtime_root.resolve(strict=True) if args.runtime_root else None,
    )
    if result:
        print(json.dumps(result))
