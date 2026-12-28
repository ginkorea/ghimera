"""Exercise one clean Milestone 12 workload in the disposable Pi-class guest."""

import hashlib
import os
import subprocess
import sys
import time
from pathlib import Path


def trial(spec):
    out = Path("/data/window")
    out.mkdir(mode=0o700)
    env = dict(
        os.environ,
        **spec["environment"],
        TMPDIR=str(out),
        PYTHONDONTWRITEBYTECODE="1",
        GIT_CONFIG_COUNT="1",
        GIT_CONFIG_KEY_0="safe.directory",
        GIT_CONFIG_VALUE_0="/frozen",
    )
    binary = "/" + spec["role"] + "/bin/ghimera-native"
    command = [
        sys.executable,
        "scripts/profile_sustained.py",
        binary,
        out / "log",
        "--seconds",
        str(spec["seconds"]),
        "--restart",
        str(spec["restart"]),
        "--interval",
        str(spec["interval"]),
        "--storage-interval",
        str(spec["storage_interval"]),
        *([] if spec.get("isolated_controller", False) else ["--with-faults"]),
        "--trace",
        out / "trace",
    ]
    outputs = ["log", "trace", "resources", "report"]
    observer = None
    time.sleep((spec["phase_seconds"] - time.time()) % 60)
    with (
        (out / "resources").open("x") as usage,
        subprocess.Popen(command, cwd="/frozen", env=env, stdout=usage) as workload,
    ):
        try:
            while not (out / "log").is_file() and workload.poll() is None:
                time.sleep(0.1)
            if not spec["pilot"] and workload.poll() is None:
                outputs.append("inventory")
                with (out / "inventory").open("x") as proof:
                    observer = subprocess.Popen(
                        [sys.executable, "/scripts/verify_sustained_inventory.py", out],
                        stdout=proof,
                        env=env,
                    )
            last = 0
            while workload.poll() is None:
                try:
                    workload.wait(timeout=30)
                except subprocess.TimeoutExpired:
                    with (out / "log").open() as log:
                        log.seek(last)
                        for line in log:
                            if line.endswith("\n"):
                                print("WINDOW", line.strip()[:380], flush=True)
                        last = log.tell()
            if workload.returncode:
                raise subprocess.CalledProcessError(workload.returncode, command)
            if observer and observer.wait(timeout=900):
                raise RuntimeError("independent inventory failed")
        finally:
            for proc in (observer, workload):
                if proc and proc.poll() is None:
                    proc.kill()
                    proc.wait()
    with (out / "report").open("x") as report:
        subprocess.run(
            [sys.executable, "scripts/sustained_report.py", out / "log", "--binary", binary],
            cwd="/frozen",
            env=env,
            stdout=report,
            check=True,
        )
    results = {}
    for name in outputs:
        with (out / name).open("rb") as source:
            results[name] = hashlib.file_digest(source, "sha256").hexdigest()
    return results
