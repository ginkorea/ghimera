"""Sample Linux test-host cooling, CPU policy and scratch headroom during qualification."""

import argparse
import json
import os
import time
from pathlib import Path

from sustained_report import ROOT, digest, require

SCOPE = ROOT / "native/tests/fixtures/resilience-scope.json"


def group_stats(plan):
    """Read only counters from our own cgroup, including the driver and page cache."""
    group = next(
        row[3:]
        for row in Path("/proc/self/cgroup").read_text().splitlines()
        if row.startswith("0::")
    )
    path = Path("/sys/fs/cgroup") / group.lstrip("/")
    limits = {key: (path / key).read_text().strip() for key in plan["cgroup_v2"]}
    require(limits == plan["cgroup_v2"], "resource limits differ from resilience-scope.json")
    require(len(os.sched_getaffinity(0)) == plan["allowed_cpus"], "expected two allowed CPUs")

    def counters(file):
        return {
            key: int(value)
            for key, value in (line.split() for line in (path / file).read_text().splitlines())
        }

    events = counters("memory.events")
    tasks = counters("pids.events")
    require(all(events[k] == plan[k] for k in ("oom", "oom_kill")), "out of memory in test scope")
    require(tasks["max"] == plan["pids_limit_failures"], "task limit reached in test scope")
    memory = counters("memory.stat")
    io = {}
    for line in (path / "io.stat").read_text().splitlines():
        device, *fields = line.split()
        io[device] = {k: int(v) for k, v in (field.split("=") for field in fields)}
    return dict(
        totals={
            name: int((path / name).read_text())
            for name in (
                "memory.current",
                "memory.peak",
                "memory.swap.current",
                "pids.current",
                "pids.peak",
            )
        },
        memory_bytes={k: memory[k] for k in ("anon", "file", "shmem", "kernel", "slab")},
        memory_events=events,
        pids_events=tasks,
        cpu=counters("cpu.stat"),
        io=io,
    )


def start_group(plan):
    return dict(inventory=digest(SCOPE), limits=plan["cgroup_v2"], initial=group_stats(plan))


def read(path):
    try:
        return path.read_text().strip().lower()
    except OSError:
        return ""


def counters(paths):
    return [int(value) for path in paths if (value := read(path)).isdecimal()]


def block_counters(device):
    """Linux block statistics count completed sectors in 512-byte units."""
    if not device or Path(device).name != device or device == "..":
        raise ValueError("use one block device name, for example nvme0n1 or mmcblk0")
    values = [int(v) for v in read(Path("/sys/class/block") / device / "stat").split()]
    if len(values) < 11 or any(v < 0 for v in values):
        raise ValueError("missing or incomplete Linux block statistics")
    counts = dict(
        reads=values[0],
        read_bytes=values[2] * 512,
        writes=values[4],
        write_bytes=values[6] * 512,
        busy_ms=values[9],
    )
    if len(values) >= 17:
        counts["flushes"] = values[15]
    return counts


def block_device(name):
    try:
        block_counters(name)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc
    return name


def sample(volume, device=None):
    thermal = Path("/sys/class/thermal")
    temperatures = counters(
        zone / "temp"
        for zone in thermal.glob("thermal_zone*")
        if read(zone / "type").startswith(("cpu", "x86_pkg_temp", "soc_thermal"))
    )
    states = counters(
        device / "cur_state"
        for device in thermal.glob("cooling_device*")
        if read(device / "type").startswith("cpufreq")
    )
    limits = counters(Path("/sys/devices/system/cpu/cpufreq").glob("policy*/scaling_max_freq"))
    space = os.statvfs(volume)
    result = dict(
        at=time.time(),
        cpu_sensors=len(temperatures),
        hottest_cpu_millicelsius=max(temperatures, default=None),
        highest_cooling_state=max(states, default=None),
        scaling_limits_khz=sorted(limits),
        available_bytes=space.f_frsize * space.f_bavail,
        free_inodes=space.f_favail if space.f_files else None,
    )
    if device is not None:
        result["host_io"] = dict(device=device, **block_counters(device))
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("volume", type=Path, help="existing synthetic scratch directory")
    parser.add_argument(
        "--seconds", type=int, default=0, help="sample once or monitor for this long"
    )
    parser.add_argument("--interval", type=int, default=60)
    parser.add_argument(
        "--block-device",
        type=block_device,
        help="report host-wide Linux block counters for this device",
    )
    args = parser.parse_args()
    if args.seconds < 0 or args.interval <= 0:
        parser.error("use nonnegative seconds and a positive interval")
    start = time.monotonic()
    while True:
        elapsed = time.monotonic() - start
        print(
            json.dumps(
                dict(sample(args.volume, args.block_device), elapsed_seconds=round(elapsed, 3))
            ),
            flush=True,
        )
        if elapsed >= args.seconds:
            break
        time.sleep(min(args.interval, args.seconds - elapsed))
