"""Measure Linux process-tree cost alongside a bounded, fault-free mixed load."""

import argparse
import json
import os
import resource
import subprocess
import sys
import time
from pathlib import Path

from sustained_report import distribution, report


def snapshot(root):
    # /proc lists the subprocesses of each thread separately. Exclude the
    # synthetic publisher and driver in the root Python process from memory.
    todo = [root]
    seen = set()
    pss = rss = fds = processes = denied = 0
    while todo:
        pid = todo.pop()
        if pid in seen:
            continue
        seen.add(pid)
        proc = Path("/proc") / str(pid)
        try:
            for task in (proc / "task").iterdir():
                try:
                    todo.extend(map(int, (task / "children").read_text().split()))
                except (ProcessLookupError, FileNotFoundError):
                    continue
            if pid != root:
                memory = {}
                for line in (proc / "smaps_rollup").read_text().splitlines():
                    if line.startswith(("Pss:", "Rss:")):
                        field, size, _ = line.split()
                        memory[field] = int(size)
                descriptors = len(list((proc / "fd").iterdir()))
                if memory:
                    processes += 1
                    rss += memory["Rss:"]
                    pss += memory["Pss:"]
                    fds += descriptors
        except (ProcessLookupError, FileNotFoundError):
            continue
        except PermissionError:
            denied += 1
    return pss, rss, fds, processes, denied


def measure(args):
    command = [
        sys.executable,
        Path(__file__).with_name("sustained.py"),
        args.binary,
        "--seconds",
        str(args.seconds),
        "--restart",
        str(args.restart),
    ]
    samples = []
    started = time.monotonic()
    with args.log.open("x") as stream, subprocess.Popen(command, stdout=stream) as job:
        try:
            while job.poll() is None:
                samples.append(snapshot(job.pid))
                try:
                    job.wait(timeout=args.interval)
                except subprocess.TimeoutExpired:
                    pass
            if job.returncode:
                raise subprocess.CalledProcessError(job.returncode, command)
        finally:
            if job.poll() is None:
                job.terminate()
    elapsed = time.monotonic() - started
    spent = resource.getrusage(resource.RUSAGE_CHILDREN)
    usage = report(args.log, args.binary)
    if not samples or usage["status"] != "completed" or not usage["settled"]["verified_archives"]:
        raise RuntimeError("missing workload or incomplete measurement")
    pss, rss, fds, counts, denied = zip(*samples, strict=True)
    print(
        json.dumps(
            dict(
                schema="ghimera.mixed-resources/1",
                log_sha256=usage["log_sha256"],
                binary_sha256=usage["run"]["binary_sha256"],
                seconds=elapsed,
                logical_cpus=len(os.sched_getaffinity(0)),
                cpu_with_driver=spent.ru_utime + spent.ru_stime,
                samples=len(samples),
                interval=args.interval,
                unreadable=sum(denied),
                aggregate_pss_kib=distribution(pss),
                aggregate_rss_kib=distribution(rss),
                aggregate_fds=distribution(fds),
                processes=distribution(counts),
            )
        )
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("log", type=Path, help="New path for the workload's JSON lines")
    parser.add_argument("--seconds", type=int, default=3600)
    parser.add_argument("--restart", type=int, default=900)
    parser.add_argument("--interval", type=float, default=1)
    options = parser.parse_args()
    if (
        not __debug__
        or not 0.1 <= options.interval <= 60
        or min(options.seconds, options.restart) < 1
    ):
        parser.error("enable assertions and use positive durations with an interval of 0.1 to 60 s")
    measure(options)
