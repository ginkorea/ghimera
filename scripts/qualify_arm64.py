"""Run paired native-only ARM64 mixed workloads in a disposable offline two-disk guest."""

import argparse
import hashlib
import json
import os
import platform
import shutil
import signal
import struct
import subprocess
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INIT = ROOT / "native/tests/guest/arm64_trial.py"
SYSTEM = ("python3", "mount", "umount", "ip")
PROFILES = {"pi5-class": (4, 8192), "constrained": (2, 2048)}
BINARY = "bin/ghimera-native"


def digest(file):
    with file.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def kernel(source, image):
    # Fedora's ARM64 EFI zboot payload. QEMU also accepts an uncompressed Image.
    body = source.read_bytes()
    if body[4:8] == b"zimg" and body[24:28] == b"zstd":
        start, length = struct.unpack_from("<II", body, 8)
        body = subprocess.run(
            ["zstd", "-dc"], input=body[start : start + length], capture_output=True, check=True
        ).stdout
    if body[56:60] != b"ARM\x64":
        raise ValueError(
            "provide an ARM64 Image or zstd zboot kernel with virtio PCI and ext4 built in"
        )
    image.write_bytes(body)


def install_dependencies(root, stages, extra=()):
    def copy(path):
        target = root / path.relative_to("/")
        target.parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(path, target)
        target.chmod(0o755)

    tools = [Path("/usr/bin") / name for name in SYSTEM + extra]
    stdlib = Path(
        subprocess.check_output(
            [tools[0], "-IS", "-c", 'import sysconfig; print(sysconfig.get_path("stdlib"))'],
            text=True,
        ).strip()
    )
    # Some distributions ship parts of the standard library only as .pyc files.
    shutil.copytree(
        stdlib,
        root / stdlib.relative_to("/"),
        ignore=shutil.ignore_patterns("__pycache__", "site-packages", "tests", "test", "*.a"),
    )
    for item in tools:
        copy(item)
    files = (
        tools
        + sorted((stdlib / "lib-dynload").glob("*.so"))
        + [path / BINARY for path in stages.values()]
    )
    libs = set()
    for path in files:
        linked = subprocess.check_output(
            ["ldd", path], text=True, env={"PATH": "/usr/bin", "LC_ALL": "C"}
        )
        for line in linked.splitlines():
            name = line.partition(" (")[0].strip().split(" => ")[-1]
            if name == "statically linked" or name.startswith("linux-vdso"):
                continue
            source = Path(os.path.normpath(name))
            if not source.is_absolute() or not source.is_file():
                raise RuntimeError(f"missing library for {path.name}: {line}")
            if not any(source.is_relative_to(stage) for stage in stages.values()):
                if not any(
                    source.is_relative_to(p) for p in ("/lib", "/lib64", "/usr/lib", "/usr/lib64")
                ):
                    raise RuntimeError("unexpected dependency outside system libraries")
                libs.add(source)
    for path in sorted(libs):
        copy(path)


def build(work, stages, args):
    root = work / "root"
    for name in ("dev", "proc", "sys", "data", "etc", "usr/lib", "usr/lib64", "run", "tmp"):
        (root / name).mkdir(mode=0o755, parents=True, exist_ok=True)
    for name in ("lib", "lib64", "bin"):
        (root / name).symlink_to(Path("usr") / name)
    (root / "etc/hosts").write_text("127.0.0.1 localhost localhost.localdomain\n::1 localhost\n")
    (root / "etc/nsswitch.conf").write_text("hosts: files\npasswd: files\ngroup: files\n")
    (root / "etc/passwd").write_text("root:x:0:0:root:/data:/usr/bin/false\n")
    (root / "etc/group").write_text("root:x:0:\n")
    for name, stage in stages.items():
        subprocess.run(["sha256sum", "--check", "--quiet", "SHA256SUMS"], cwd=stage, check=True)
        for child in ("bin", "lib"):
            shutil.copytree(stage / child, root / name / child)
    kernel(args.kernel, work / "Image")
    extra = ()
    if args.window or args.estimate:
        import arm64_window

        extra = arm64_window.TOOLS
    install_dependencies(root, stages, extra)
    for folder in ("scripts", "native/tests"):
        target = root / folder
        target.mkdir(parents=True)
        for path in (ROOT / folder).glob("*.py"):
            shutil.copyfile(path, target / path.name)
    shutil.copytree(
        ROOT / "native/tests/fixtures",
        root / "native/tests/fixtures",
        ignore=shutil.ignore_patterns("__pycache__"),
    )
    shutil.copyfile(INIT, root / "init")
    (root / "init").chmod(0o755)
    plan = dict(
        schema="ghimera.qualification-arm64/1",
        emulated=True,
        accelerator=args.accel,
        profile=args.profile,
        kernel_sha256=digest(work / "Image"),
        filesystem=args.filesystem,
        cycles=args.cycles,
        pairs=args.pairs,
        binaries={role: digest(stage / BINARY) for role, stage in stages.items()},
        fixtures={
            p: digest(root / p)
            for p in (
                "init",
                "scripts/benchmark_writes.py",
                "native/tests/fixtures/portable.json",
                "native/tests/fixtures/resilience.json",
            )
        },
    )
    if args.window or args.estimate:
        if args.estimate:
            arm64_window.checkout(root, arm64_window.SHORT)
            plan["estimate"] = arm64_window.estimate(args.estimate, args.isolate_controller)
            name = arm64_window.ESTIMATE
            plan["fixtures"][name] = digest(root / name)
        else:
            plan["window"] = arm64_window.stage(root, args.window, args.pilot)
        plan["cycles"] = plan["pairs"] = 0
        guest = "scripts/arm64_sustained.py"
        shutil.copyfile(INIT.with_name("arm64_sustained.py"), root / guest)
        for name in (
            guest,
            "scripts/verify_sustained_inventory.py",
            arm64_window.GATE,
            arm64_window.PAIR,
        ):
            plan["fixtures"][name] = digest(root / name)
    else:
        plan["reference_storage"] = args.reference_storage
    (root / "ghimera-arm64.json").write_text(json.dumps(plan))
    data_mib = arm64_window.PROFILES["data_mib"] if (args.window or args.estimate) else 2048
    for drive, size in (("system", 1024), ("data", data_mib)):
        with (work / drive).open("xb") as out:
            out.truncate(size << 20)
    subprocess.run(["mkfs.ext4", "-q", "-m", "0", "-d", root, work / "system"], check=True)
    subprocess.run(["mkfs." + args.filesystem, "-q", work / "data"], check=True)
    return plan


def run(work, plan):
    cpus, memory = PROFILES[plan["profile"]]
    args = [
        "qemu-system-aarch64",
        "-no-user-config",
        "-nodefaults",
        "-no-reboot",
        "-nic",
        "none",
        "-monitor",
        "none",
        "-display",
        "none",
        "-serial",
        "stdio",
        "-machine",
        "virt,gic-version=3",
        "-accel",
        "kvm" if plan["accelerator"] == "kvm" else "tcg,thread=multi",
        "-cpu",
        "host" if plan["accelerator"] == "kvm" else "cortex-a76",
        "-smp",
        str(cpus),
        "-m",
        f"{memory}M",
        "-kernel",
        "Image",
        "-append",
        "console=ttyAMA0 panic=-1 loglevel=4 root=/dev/vda rootwait=20 ro "
        "init=/init selinux=0 audit=0 random.trust_cpu=on",
        "-drive",
        "file=system,if=none,id=os,format=raw,readonly=on",
        "-device",
        "virtio-blk-pci,drive=os",
        "-drive",
        "file=data,if=none,id=data,format=raw",
        "-device",
        "virtio-blk-pci,drive=data",
    ]
    plan.update(
        command=args,
        cpus=cpus,
        memory_mib=memory,
        qemu=subprocess.check_output([args[0], "--version"], text=True).splitlines()[0],
        system_digest=digest(work / "system"),
    )
    (work / "plan.json").write_text(json.dumps(plan, indent=2) + "\n")

    def expired(*_):
        raise TimeoutError("ARM64 trial exceeded its limit")

    signal.signal(signal.SIGALRM, expired)
    start = time.monotonic()
    with (
        (work / "serial.log").open("x") as log,
        subprocess.Popen(
            args,
            cwd=work,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
        ) as process,
    ):
        signal.alarm(
            (plan["window"]["seconds"] + 3600)
            if "window" in plan
            else (3600 * max(1, plan["pairs"]))
        )
        try:
            for line in process.stdout:
                log.write(line)
                log.flush()
                if line.strip() in {"GHIMERA_ARM_DONE", "GHIMERA_ARM_FAILED"}:
                    break
        finally:
            signal.alarm(0)
            process.terminate()
            try:
                process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    print(f"Guest time {time.monotonic() - start:.2f}s", flush=True)


def verify(work):
    plan = json.loads((work / "plan.json").read_bytes())
    assert (
        digest(work / "Image") == plan["kernel_sha256"]
        and digest(work / "system") == plan["system_digest"]
    )
    root = work / "root"
    assert plan["schema"] == "ghimera.qualification-arm64/1" and plan["emulated"] is True
    assert PROFILES[plan["profile"]] == (plan["cpus"], plan["memory_mib"])
    command = plan["command"]
    accelerator = plan.get("accelerator", "tcg")
    assert accelerator in ("tcg", "kvm")
    assert command[command.index("-accel") + 1].split(",")[0] == accelerator
    assert command[command.index("-cpu") + 1] == ("host" if accelerator == "kvm" else "cortex-a76")
    built = json.loads((root / "ghimera-arm64.json").read_bytes())
    assert all(plan.get(k) == v for k, v in built.items())
    assert all(digest(root / k) == v for k, v in plan["fixtures"].items())
    for role in ("before", "after"):
        assert digest(root / role / BINARY) == plan["binaries"][role]
    log = (work / "serial.log").read_text().splitlines()
    assert log and "GHIMERA_ARM_DONE" in log and "GHIMERA_ARM_FAILED" not in log, log[-12:]
    rows = [
        json.loads(row.removeprefix("GHIMERA_ARM "))
        for row in log
        if row.startswith("GHIMERA_ARM ")
    ]
    boot, *observations = rows
    assert boot["event"] == "boot" and boot["cpus"] == plan["cpus"]
    assert plan["memory_mib"] * 910 < boot["memory_kib"] <= plan["memory_mib"] * 1024
    mounts = {path: (device, kind, opts.split(",")) for device, path, kind, opts in boot["mounts"]}
    assert mounts["/"][1] == "ext4" and "ro" in mounts["/"][2]
    assert mounts["/data"][:2] == ("/dev/vdb", plan["filesystem"]) and "rw" in mounts["/data"][2]
    if "estimate" in plan:
        import arm64_window

        (event,) = observations
        measured = arm64_window.verify_estimate(work, plan, event)
        summary = dict(plan=plan, rows=rows, estimate=measured)
        (work / "results.json").write_text(json.dumps(summary, indent=2) + "\n")
        print(
            "Verified emulated short estimate",
            plan["estimate"]["role"],
            measured["waves"],
            "waves, concurrent fault suites",
            measured["fault_cycles"],
        )
        return
    if "window" in plan:
        import arm64_window

        (event,) = observations
        arm64_window.verify(work, plan, event)
        (work / "results.json").write_text(json.dumps(dict(plan=plan, rows=rows), indent=2) + "\n")
        print(
            "Verified ARM64",
            plan["window"]["role"],
            "pilot" if plan["window"]["pilot"] else "four-hour window",
        )
        return
    *pairs, shared = observations
    assert len(pairs) == 2 * plan["pairs"]
    for i, row in enumerate(pairs):
        assert row["event"] == "pair" and row["index"] == i // 2
        role = "before" if i % 4 in (0, 3) else "after"
        result = row["result"]
        assert row["role"] == role and result["binary_sha256"] == plan["binaries"][role]
        if "reference_storage" in plan:
            encoding = plan["reference_storage"] if role == "before" else "gzip"
            assert encoding in ("plain", "gzip") and row["journal_and_outbox"] == encoding
        assert result["native_only"] and result["stats"]["native_outbox"] == 0
        n = plan["cycles"]
        assert (
            result["cycles"],
            result["watches"],
            result["private"],
            result["studies"],
            result["versions"],
        ) == (n, n + 2, n * 12, n, n + 6)
        assert (
            row["guest_disks"]["vdb"]["write_bytes"] > 0
            and row["guest_disks"]["vda"]["write_bytes"] == 0
        )
    inventory = json.loads((root / "native/tests/fixtures/portable.json").read_bytes())
    assert shared == {"event": "shared", "inventory": inventory["shared"]["counts"]}
    (work / "results.json").write_text(json.dumps(dict(plan=plan, rows=rows), indent=2) + "\n")
    print(
        "Verified native ARM64 simulation",
        plan["profile"],
        plan["filesystem"],
        len(pairs),
        "samples",
        flush=True,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--kernel", type=Path)
    parser.add_argument("--before", type=Path)
    parser.add_argument("--after", type=Path)
    parser.add_argument("--profile", choices=PROFILES, default="pi5-class")
    parser.add_argument("--filesystem", choices=("ext4", "btrfs"), default="ext4")
    parser.add_argument(
        "--accel", choices=("tcg", "kvm"), default="tcg", help="use kvm for host CPU virtualization"
    )
    parser.add_argument("--cycles", type=int, default=8)
    parser.add_argument("--pairs", type=int, default=3)
    parser.add_argument("--reference-storage", choices=("plain", "gzip"), default="plain")
    parser.add_argument(
        "--window", choices=("before", "after"), help="one frozen four-hour KVM window"
    )
    parser.add_argument("--pilot", action="store_true", help="short infrastructure test only")
    parser.add_argument(
        "--estimate", choices=("before", "after"), help="short emulated M13 controller with faults"
    )
    parser.add_argument(
        "--isolate-controller",
        action="store_true",
        help="measure restart, kill and audit separately from the background fault suite",
    )
    args = parser.parse_args()
    if args.isolate_controller and not args.estimate:
        parser.error("--isolate-controller can only be used for a short --estimate")
    if args.estimate:
        reader = "debugfs" if args.filesystem == "ext4" else "btrfs"
        if (
            args.window
            or args.accel != "tcg"
            or args.profile != "pi5-class"
            or not shutil.which(reader)
        ):
            parser.error(f"--estimate needs TCG, pi5-class, {reader} and no --window")
    if (args.window or args.estimate) and args.reference_storage != "plain":
        parser.error("--reference-storage only applies to paired trials")
    if args.pilot and not args.window:
        parser.error("--pilot needs --window")
    if args.window:
        reader = "debugfs" if args.filesystem == "ext4" else "btrfs"
        if args.profile != "pi5-class" or args.accel != "kvm" or not shutil.which(reader):
            parser.error(
                f"guest windows require pi5-class, --accel kvm and the host {reader} utility"
            )
    work = args.work.resolve()
    if not __debug__:
        parser.error("verification requires Python assertions")
    if not args.verify:
        if not (
            args.kernel
            and args.before
            and args.after
            and platform.machine() == "aarch64"
            and 1 <= args.cycles <= 120
            and 1 <= args.pairs <= 10
        ):
            parser.error("ARM64 needs a kernel, two packages, 1..120 cycles and 1..10 pairs")
        work.mkdir(mode=0o700)
        plan = build(
            work, {name: getattr(args, name).resolve() for name in ("before", "after")}, args
        )
        run(work, plan)
    verify(work)


if __name__ == "__main__":
    main()
