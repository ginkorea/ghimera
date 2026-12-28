#!/usr/bin/python3 -IBS
"""PID 1 in the private two-disk ARM64 qualification guest. All inputs are synthetic."""

import hashlib
import json
import os
import signal
import subprocess
import sys
import time
import traceback
from pathlib import Path

if (
    os.getpid() != 1
    or not Path("/ghimera-arm64.json").is_file()
    or not Path("/dev/vdb").is_block_device()
):
    raise SystemExit(125)


def run(*args):
    subprocess.run(args, check=True)


def mount(kind, name, where):
    run("/usr/bin/mount", "-n", "-i", "-t", kind, name, where)


def disk(name):
    fields = list(map(int, Path(f"/sys/block/{name}/stat").read_text().split()))
    return {"read_bytes": fields[2] * 512, "write_bytes": fields[6] * 512, "writes": fields[4]}


def emit(**fields):
    print("GHIMERA_ARM " + json.dumps(fields, separators=(",", ":")), flush=True)


def experiment():
    os.environ.update(PATH="/usr/bin", TMPDIR="/data", HOME="/data", LC_ALL="C.UTF-8", TZ="UTC")
    os.umask(0o077)
    mount("proc", "proc", "/proc")
    mount("sysfs", "sysfs", "/sys")
    if os.uname().machine != "aarch64" or os.listdir("/sys/class/net") != ["lo"]:
        raise RuntimeError("an isolated ARM64 guest is required")
    run("/usr/bin/ip", "link", "set", "lo", "up")
    plan = json.loads(Path("/ghimera-arm64.json").read_bytes())
    mount(plan["filesystem"], "/dev/vdb", "/data")
    Path("/data/tmp").mkdir(mode=0o700)
    run("/usr/bin/mount", "-n", "--bind", "/data/tmp", "/tmp")
    mounts = [
        row.split()[:4]
        for row in Path("/proc/mounts").read_text().splitlines()
        if row.split()[1] in {"/", "/data"}
    ]
    assert os.stat("/").st_dev != os.stat("/data").st_dev
    assert any(row[1:3] == ["/", "ext4"] for row in mounts)
    assert any(row[:3] == ["/dev/vdb", "/data", plan["filesystem"]] for row in mounts)
    sys.path[:0] = ["/scripts", "/native/tests"]
    from benchmark_writes import measure
    from portable_trial import shared, watches

    watches.BINARY = "/after/bin/ghimera-native"

    emit(
        event="boot",
        cpus=os.cpu_count(),
        kernel=os.uname().release,
        mounts=mounts,
        memory_kib=int(Path("/proc/meminfo").read_text().split()[1]),
    )
    for role, sha in plan["binaries"].items():
        assert hashlib.sha256(Path(f"/{role}/bin/ghimera-native").read_bytes()).hexdigest() == sha
    if "window" in plan or "estimate" in plan:
        from arm64_sustained import trial

        mode = "window" if "window" in plan else "estimate"

        os.sync()
        before = {name: disk(name) for name in ("vda", "vdb")}
        digests = trial(plan[mode])
        emit(event=mode, role=plan[mode]["role"], digests=digests, guest_disks=delta(before))
    else:
        pairs(plan, measure, shared)
    os.sync()
    run("/usr/bin/umount", "-n", "/tmp", "/data")


def delta(before):
    os.sync()
    return {name: {k: v - before[name][k] for k, v in disk(name).items()} for name in before}


def pairs(plan, measure, shared):
    for index in range(plan["pairs"]):
        for role in ("before", "after") if index % 2 == 0 else ("after", "before"):
            storage = "gzip" if role == "after" else plan["reference_storage"]
            for key in ("GHIMERA_JOURNAL_STORAGE", "GHIMERA_OUTBOX_STORAGE"):
                os.environ[key] = storage
            os.sync()
            before = {name: disk(name) for name in ("vda", "vdb")}
            start = time.monotonic()
            result = measure(
                Path(f"/{role}/bin/ghimera-native"), plan["cycles"], None, native_only=True
            )
            changes = delta(before)
            emit(
                event="pair",
                index=index,
                role=role,
                journal_and_outbox=storage,
                result=result,
                full_seconds=time.monotonic() - start,
                guest_disks=changes,
            )
    emit(event="shared", inventory=shared("/after/bin/ghimera-native"))


try:
    experiment()
except BaseException:
    traceback.print_exc()
    print("GHIMERA_ARM_FAILED", flush=True)
else:
    print("GHIMERA_ARM_DONE", flush=True)
while True:
    signal.pause()
