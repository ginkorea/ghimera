"""Sample Linux test-host cooling, CPU policy and scratch headroom during qualification."""

import argparse
import json
import os
import time
from pathlib import Path


def read(path):
    try:
        return path.read_text().strip().lower()
    except OSError:
        return ""


def counters(paths):
    return [int(value) for path in paths if (value := read(path)).isdecimal()]


def sample(volume):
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
    return dict(
        at=time.time(),
        cpu_sensors=len(temperatures),
        hottest_cpu_millicelsius=max(temperatures, default=None),
        highest_cooling_state=max(states, default=None),
        scaling_limits_khz=sorted(limits),
        available_bytes=space.f_frsize * space.f_bavail,
        free_inodes=space.f_favail if space.f_files else None,
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("volume", type=Path, help="existing synthetic scratch directory")
    parser.add_argument(
        "--seconds", type=int, default=0, help="sample once or monitor for this long"
    )
    parser.add_argument("--interval", type=int, default=60)
    args = parser.parse_args()
    if args.seconds < 0 or args.interval <= 0:
        parser.error("use nonnegative seconds and a positive interval")
    start = time.monotonic()
    while True:
        elapsed = time.monotonic() - start
        print(json.dumps(dict(sample(args.volume), elapsed_seconds=round(elapsed, 3))), flush=True)
        if elapsed >= args.seconds:
            break
        time.sleep(min(args.interval, args.seconds - elapsed))
