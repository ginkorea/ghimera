"""Stage the original comparison driver and check results from an unmounted ARM64 guest."""

import hashlib
import json
import subprocess
import tempfile
from pathlib import Path

from compare_sustained import PLAN, window
from sustained_report import ROOT, digest, report, require

GATE = "native/tests/fixtures/portable-arm-window.json"
TEST = json.loads((ROOT / GATE).read_bytes())
PAIR = "native/tests/fixtures/portable-arm-pair.json"
PROFILES = json.loads((ROOT / PAIR).read_bytes())
TOOLS = ("git", "env", "realpath", "dirname", "bwrap", "bash", "pgrep")
OUTPUTS = ("log", "trace", "resources", "report")


def check_checkout(tree):
    def revision(ref):
        return subprocess.check_output(["git", "rev-parse", ref], cwd=tree, text=True).strip()

    require(
        revision("HEAD") == TEST["revision"] and revision("HEAD^{tree}") == TEST["tree"],
        "wrong reference",
    )
    subprocess.run(["git", "diff", "--exit-code", "--quiet", "HEAD"], cwd=tree, check=True)
    require(all(digest(tree / p) == sha for p, sha in TEST["files"].items()), "wrong workload")


def stage(root, role, pilot):
    # Do not copy user configuration or credentials into the disk image.
    tree = root / "frozen"
    subprocess.run(["git", "init", "--quiet", tree], check=True)
    subprocess.run(
        ["git", "fetch", "--quiet", "--no-tags", "--depth=1", ROOT, TEST["revision"]],
        cwd=tree,
        check=True,
    )
    subprocess.run(["git", "checkout", "--quiet", "--detach", "FETCH_HEAD"], cwd=tree, check=True)
    check_checkout(tree)
    return dict(
        role=role,
        pilot=pilot,
        environment=TEST["roles"][role],
        seconds=TEST["pilot_seconds"] if pilot else PLAN["seconds"],
        restart=PLAN["restart_seconds"],
        interval=TEST["interval"],
        storage_interval=TEST["pilot_storage_interval"] if pilot else TEST["storage_interval"],
        phase_seconds=TEST["phase_seconds"],
    )


def extract(work, filesystem, names):
    # Keep the disposable guest images unmounted on the test host.
    image = work / "data"
    require(image.is_file() and not image.is_symlink(), "expected a regular data image")
    if filesystem == "ext4":
        for name in names:
            result = subprocess.run(
                ["debugfs", "-R", "cat /window/" + name, image],
                check=True,
                capture_output=True,
            )
            yield name, result.stdout
        return
    require(filesystem == "btrfs", "unknown filesystem")
    with tempfile.TemporaryDirectory(dir=work) as target:
        subprocess.run(
            ["btrfs", "restore", "--path-regex", "^/(|window(|/.*))$", image, target],
            check=True,
            capture_output=True,
        )
        for name in names:
            yield name, (Path(target) / "window" / name).read_bytes()


def readback(work, filesystem, hashes, pilot):
    # Require the exact files digested after final audit and before unmount.
    out = work / "window"
    out.mkdir(mode=0o700, exist_ok=True)
    names = OUTPUTS if pilot else (*OUTPUTS, "inventory")
    require(set(names) == set(hashes), "incomplete output list")
    for name, data in extract(work, filesystem, names):
        require(
            data and hashlib.sha256(data).hexdigest() == hashes[name],
            "guest output mismatch: " + name,
        )
        path = out / name
        if not path.exists():
            with path.open("xb") as file:
                file.write(data)
        require(digest(path) == hashes[name], "extracted output changed: " + name)
    return out


def verify(work, plan, event):
    root = work / "root"
    tree = root / "frozen"
    check_checkout(tree)
    spec = plan["window"]
    role = spec["role"]
    device = event["guest_disks"]
    require(
        plan["profile"] == TEST["profile"]
        and plan["filesystem"] in PROFILES["data_filesystems"]
        and plan["cpus"] == TEST["vcpus"]
        and plan["memory_mib"] == TEST["memory_mib"]
        and plan["accelerator"] == PROFILES["accelerator"]
        and (work / "data").stat().st_size == PROFILES["data_mib"] << 20
        and digest(root / PAIR) == digest(ROOT / PAIR)
        and plan["binaries"]["before"] == PLAN["binary_sha256"]
        and plan["binaries"]["before"] != plan["binaries"]["after"]
        and digest(root / GATE) == digest(ROOT / GATE)
        and event["event"] == "window"
        and event["role"] == role
        and spec["environment"] == TEST["roles"][role]
        and device["vdb"]["write_bytes"] > 0
        and device["vda"]["write_bytes"] == 0,
        "wrong guest window",
    )
    binary = root / role / "bin/ghimera-native"
    out = readback(work, plan["filesystem"], event["digests"], spec["pilot"])
    if spec["pilot"]:
        measured = report(out / "log", binary, fixture_root=tree)
        require(
            measured == json.loads((out / "report").read_bytes())
            and measured["status"] == "completed"
            and measured["run"]["seconds"] == TEST["pilot_seconds"]
            and measured["fault_cycles"] == 1,
            "incomplete pilot",
        )
        return
    window(tree, out, binary)
