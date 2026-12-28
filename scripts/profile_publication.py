"""Diagnose sync stalls in the portable pilot. Do not use traced rates for capacity."""

import argparse
import collections
import json
import os
import shlex
import tempfile
from pathlib import Path

from benchmark_handoff import ARRIVALS, HOUR, LOAD, measure
from benchmark_writes import LINE, kind
from sustained_report import digest, distribution


def instrument(root, tracer, binary):
    wrapper = root / "pilot"
    # -D preserves the service PID for the normal counters and termination checks.
    # Trace only the two live services. No argument payloads or fixture bodies.
    common = [
        str(tracer),
        "-D",
        "-ff",
        "-s",
        "0",
        "-yy",
        "-qq",
        "-ttt",
        "-T",
        "-e",
        "trace=fsync,fdatasync",
        "-o",
    ]
    program = ["#!/bin/sh", 'case "$1:$2" in']
    for args, role in (("api:*", "collector"), ("publish:serve", "publisher")):
        command = shlex.join([*common, str(root / role), str(binary)])
        program.append(f'  {args}) exec {command} "$@" ;;')
    program += ["esac", "exec " + shlex.quote(str(binary)) + ' "$@"']
    wrapper.write_text("\n".join(program) + "\n")
    wrapper.chmod(0o700)
    return wrapper


def aggregate(root, role):
    times = collections.defaultdict(list)
    slow = []
    for log in root.glob(role + ".*"):
        for row in log.read_text().splitlines():
            if not row or "+++" in row or "---" in row:
                continue
            match = LINE.match(row)
            if not match or match[5] != "0":
                raise ValueError(f"failed or unrecognized {role} sync")
            at, _, _, path, _, duration = match.groups()
            family = "recipient" if "/portable/v1/" in path else kind(path)
            ms = 1000 * float(duration)
            times[family].append(ms)
            if ms >= 50:
                slow.append((float(at), float(at) + ms / 1000))
    if not times["wal"]:
        raise ValueError(f"missing {role} WAL activity")
    # Multiple threads can be waiting on the filesystem simultaneously.
    intervals = []
    for at, end in sorted(slow):
        if intervals and at <= intervals[-1][1]:
            intervals[-1][1] = max(end, intervals[-1][1])
        else:
            intervals.append([at, end])
    return dict(
        by_store={
            key: dict(
                calls=len(values),
                total_ms=round(sum(values), 3),
                ms=distribution(values),
                over_50_ms=sum(v >= 50 for v in values),
                over_250_ms=sum(v >= 250 for v in values),
            )
            for key, values in sorted(times.items())
        },
        stalls=len(intervals),
        slow_wait_seconds=round(sum(end - at for at, end in intervals), 4),
        slow_intervals_ms=distribution([(end - at) * 1000 for at, end in intervals]),
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("strace", type=Path)
    parser.add_argument("--wake-on-write", action="store_true")
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    cpus = sorted(os.sched_getaffinity(0))[: LOAD["cpus"]]
    assert len(cpus) == LOAD["cpus"]
    os.sched_setaffinity(0, cpus)
    binary = args.binary.resolve()
    (rate,) = ARRIVALS["offers"]["disk_hour"]["per_second"]
    with tempfile.TemporaryDirectory(prefix="ghimera-sync-") as tmp:
        root = Path(tmp)
        wrapper = instrument(root, args.strace.resolve(), binary)
        metrics = measure(
            wrapper,
            True,
            HOUR["pilot_seconds"],
            rate,
            HOUR["directory_workers"],
            hourly=True,
            scoped=True,
            wake=args.wake_on_write,
        )
        print(
            json.dumps(
                dict(
                    cpus=cpus,
                    tracer_sha256=digest(args.strace),
                    binary_sha256=digest(binary),
                    traced=True,
                    metrics=metrics["metrics"],
                    observations=metrics["evidence"],
                    wake_on_write=args.wake_on_write,
                    collector=aggregate(root, "collector"),
                    publisher=aggregate(root, "publisher"),
                )
            )
        )


if __name__ == "__main__":
    main()
