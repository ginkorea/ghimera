"""Measure Linux process-tree cost alongside a bounded mixed load."""

import argparse
import contextlib
import json
import os
import resource
import stat
import subprocess
import sys
import threading
import time
from pathlib import Path

from profile_target import SCOPE, group_stats, start_group
from sustained_report import digest, distribution, report, require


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


def service_root(driver, binary):
    """Find only the native API child of the measured workload's main thread."""
    task = Path("/proc") / str(driver) / "task" / str(driver)
    try:
        children = (task / "children").read_text().split()
    except (ProcessLookupError, FileNotFoundError):
        return None
    for child in children:
        try:
            args = (Path("/proc") / child / "cmdline").read_bytes().split(b"\0")
        except (ProcessLookupError, FileNotFoundError):
            continue
        if len(args) > 3 and args[:3] == [os.fsencode(binary), b"api", b"--socket"]:
            path = Path(os.fsdecode(args[3]))
            if path.name == "api.sock" and path.parent.name.startswith("ghn-"):
                return path.parent
    return None


def storage(root):
    """Sample sizes only. A live scan can overlap file creation or retirement."""
    began = time.monotonic()
    stores = {}
    vanished = 0
    for directory, _, files in os.walk(root):
        parts = Path(directory).relative_to(root).parts
        store = parts[0] if parts else "other"
        if store == "state":
            store = "missions" if parts[1:2] == ("missions",) else "control"
        if store not in {"control", "missions", "runs", "out", "research", "private"}:
            store = "other"
        for name in files:
            try:
                info = os.stat(os.path.join(directory, name), follow_symlinks=False)
            except FileNotFoundError:
                vanished += 1
                continue
            if stat.S_ISREG(info.st_mode):
                totals = stores.setdefault(store, dict(logical=0, allocated=0, files=0))
                totals["logical"] += info.st_size
                totals["allocated"] += info.st_blocks * 512
                totals["files"] += 1
    return dict(stores=stores, vanished=vanished, scan_seconds=time.monotonic() - began)


@contextlib.contextmanager
def monitor(root, *, interval=1, volume=False):
    """Measure children and either a dedicated volume or just this trial's files."""
    scratch = os.getenv("GHIMERA_TRIAL_SCRATCH") if volume else None
    if scratch:
        require(Path(scratch) == root.parent == Path("/tmp"), "unexpected trial directory")
    done = threading.Event()
    stats = dict(samples=0, failures=0)

    def sample_directory():
        result = storage(Path(scratch))
        stats["storage_samples"] = stats.get("storage_samples", 0) + 1
        stats["walk_seconds"] = stats.get("walk_seconds", 0) + result["scan_seconds"]
        for field in ("files", "allocated", "logical"):
            total = sum(store[field] for store in result["stores"].values())
            stats[field] = max(total, stats.get(field, 0))

    def measure_tree():
        next_walk = 0
        while not done.is_set():
            try:
                pss, rss, fds, count, denied = snapshot(os.getpid())
                values = dict(pss_kib=pss, rss_kib=rss, fds=fds, processes=count)
                if volume and not scratch:
                    fs = os.statvfs(root)
                    values.update(
                        used_bytes=(fs.f_blocks - fs.f_bfree) * fs.f_frsize,
                        inodes=fs.f_files - fs.f_ffree,
                    )
                elif scratch:
                    # A dedicated directory on a shared device has no separate
                    # statvfs counters. Keep whole-trial walks off the hot path.
                    if time.monotonic() >= next_walk:
                        sample_directory()
                        next_walk = time.monotonic() + 300
                    private = storage(root / "private")["stores"]
                    values["temp_bytes"] = sum(store["allocated"] for store in private.values())
                else:
                    stores = storage(root)["stores"]
                    values.update(
                        allocated_bytes=sum(store["allocated"] for store in stores.values()),
                        files=sum(store["files"] for store in stores.values()),
                        temp_bytes=stores.get("private", {}).get("allocated", 0),
                    )
                for key, value in values.items():
                    stats[key] = max(value, stats.get(key, 0))
                stats["samples"] += 1
                stats["failures"] += denied
            except OSError:
                stats["failures"] += 1
            done.wait(interval)

    thread = threading.Thread(target=measure_tree)
    thread.start()
    try:
        yield stats
    finally:
        done.set()
        thread.join()
        if scratch:
            sample_directory()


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
    if args.with_faults:
        command.append("--with-faults")
    plan = json.loads(SCOPE.read_bytes()) if args.constrained else None
    scope = {}
    if plan:
        scope["cgroup"] = start_group(plan)
    samples = []
    sizes = []
    started = time.monotonic()
    next_size = next_group = started
    with (
        args.trace.open("x") if args.trace else contextlib.nullcontext() as trace,
        args.log.open("x") as stream,
        subprocess.Popen(command, stdout=stream) as job,
    ):
        try:
            if trace:
                header = dict(
                    binary_sha256=digest(args.binary),
                    interval=args.interval,
                    storage_interval=args.storage_interval,
                    started=time.time(),
                    affinity=sorted(os.sched_getaffinity(0)),
                    **scope,
                )
                print(json.dumps(header), file=trace, flush=True)
            while job.poll() is None:
                samples.append(snapshot(job.pid))
                now = time.monotonic()
                scan = None
                if args.storage_interval and now >= next_size:
                    root = service_root(job.pid, args.binary.resolve())
                    if root:
                        scan = dict(seconds=now - started, **storage(root))
                        sizes.append(scan)
                        next_size = now + args.storage_interval
                if trace:
                    pss, rss, fds, processes, denied = samples[-1]
                    sample = dict(
                        seconds=now - started,
                        pss_kib=pss,
                        rss_kib=rss,
                        fds=fds,
                        processes=processes,
                        unreadable=denied,
                    )
                    if plan and now >= next_group:
                        sample["cgroup"] = group_stats(plan)
                        next_group = now + 60
                    if scan is not None:
                        sample["storage"] = scan
                    print(json.dumps(sample), file=trace, flush=True)
                try:
                    job.wait(timeout=args.interval)
                except subprocess.TimeoutExpired:
                    pass
            if job.returncode:
                raise subprocess.CalledProcessError(job.returncode, command)
        finally:
            if job.poll() is None:
                job.terminate()
    if args.storage_interval and not sizes:
        raise RuntimeError("no storage samples available")
    elapsed = time.monotonic() - started
    spent = resource.getrusage(resource.RUSAGE_CHILDREN)
    usage = report(args.log, args.binary)
    if not samples or usage["status"] != "completed" or not usage["settled"]["verified_archives"]:
        raise RuntimeError("missing workload or incomplete measurement")
    if plan:
        scope["cgroup"]["final"] = group_stats(plan)
        scope["cgroup"]["full_trial"] = (
            args.with_faults
            and args.seconds == plan["duration_seconds"]
            and args.restart == plan["restart_seconds"]
            and usage["fault_cycles"] == plan["fault_cycles"]
        )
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
                fault_cycles=usage["fault_cycles"],
                storage=sizes,
                **scope,
            )
        )
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("log", type=Path, help="New path for the workload's JSON lines")
    parser.add_argument(
        "--trace",
        type=Path,
        help="write individual process and storage samples to a new JSON lines file",
    )
    parser.add_argument("--seconds", type=int, default=3600)
    parser.add_argument("--restart", type=int, default=900)
    parser.add_argument("--interval", type=float, default=1)
    parser.add_argument(
        "--with-faults",
        action="store_true",
        help="include separate fault trials in measured child processes",
    )
    parser.add_argument(
        "--storage-interval",
        type=int,
        default=0,
        help="sample logical and allocated bytes every N seconds (at least 60, 0 disables)",
    )
    parser.add_argument(
        "--constrained",
        action="store_true",
        help="verify the limits in resilience-scope.json and measure this cgroup",
    )
    options = parser.parse_args()
    if (
        not __debug__
        or not 0.1 <= options.interval <= 60
        or min(options.seconds, options.restart) < 1
    ):
        parser.error("enable assertions and use positive durations with an interval of 0.1 to 60 s")
    if options.storage_interval and options.storage_interval < 60:
        parser.error("use a storage interval of 0 or at least 60 s")
    measure(options)
