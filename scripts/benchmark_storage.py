"""Measure sync costs and compare verified native snapshots of the synthetic history fixture."""

import argparse
import hashlib
import json
import os
import random
import subprocess
import tempfile
import time
from contextlib import contextmanager
from pathlib import Path

from benchmark_retained import storage, timed
from profile_target import block_counters, block_device

SIZES = (1024, 4096, 8192)
MODES = {"fsync": 0, "fdatasync": 0, "dsync": os.O_DSYNC, "sync": os.O_SYNC}


def counters():
    return {
        k: int(v)
        for k, v in (line.split(": ") for line in Path("/proc/self/io").read_text().splitlines())
    }


def difference(after, before):
    return {k: after[k] - before[k] for k in before}


def volume(path):
    space = os.statvfs(path)
    return dict(available_bytes=space.f_bavail * space.f_frsize, free_inodes=space.f_favail)


@contextmanager
def observe(args):
    sample = dict(free_before=volume(args.scratch))
    if args.block_device:
        start = block_counters(args.block_device)
    tick = time.monotonic()
    yield sample
    sample["seconds_with_checks"] = time.monotonic() - tick
    if args.block_device:
        sample["shared_device"] = dict(
            name=args.block_device, **difference(block_counters(args.block_device), start)
        )
    sample["free_after"] = volume(args.scratch)


def probe(path, payload, size, mode, rewrite):
    if rewrite:
        with path.open("xb") as file:
            file.write(bytes(len(payload)))
            file.flush()
            os.fsync(file.fileno())
    before = counters()
    start = time.monotonic()
    flags = os.O_WRONLY | os.O_CLOEXEC | MODES[mode]
    flags |= os.O_NOFOLLOW if rewrite else os.O_CREAT | os.O_EXCL
    fd = os.open(path, flags, 0o600)
    try:
        for pos in range(0, len(payload), size):
            if os.write(fd, payload[pos : pos + size]) != size:
                raise OSError("incomplete probe write")
            if mode == "fsync":
                os.fsync(fd)
            elif mode == "fdatasync":
                os.fdatasync(fd)
    finally:
        os.close(fd)
    seconds = time.monotonic() - start
    usage = difference(counters(), before)
    assert usage["wchar"] == len(payload)
    assert path.read_bytes() == payload
    return dict(seconds=seconds, **usage)


def sync_cost(args):
    data = random.Random(9713).randbytes(max(SIZES) * args.writes)
    for repetition in range(args.pairs):
        for mode in MODES:
            for size in SIZES:
                for rewrite in (False, True):
                    with tempfile.TemporaryDirectory(dir=args.scratch) as temp:
                        path = Path(temp) / "log"
                        with observe(args) as observation:
                            metrics = probe(path, data[: size * args.writes], size, mode, rewrite)
                        yield dict(
                            repetition=repetition,
                            mode=mode,
                            bytes_per_write=size,
                            writes=args.writes,
                            rewrite=rewrite,
                            metrics=metrics,
                            **observation,
                        )


def copies(args):
    arm = [("prior", args.prior.resolve()), ("candidate", args.candidate.resolve())]
    root = args.history / "export"
    digest = json.loads((root / "review.json").read_bytes())["proof"]["snapshot_sha256"]
    source = root / "current"
    for pair in range(args.pairs):
        for role, exe in arm[:: (-1 if pair % 2 else 1)]:
            binary = hashlib.sha256(exe.read_bytes()).hexdigest()
            with tempfile.TemporaryDirectory(dir=args.scratch) as temp:
                snapshot = Path(temp) / "verified"
                with observe(args) as observation:
                    report, copy = timed(exe, "backup", source, snapshot, "--apply")
                    verified, verify = timed(exe, "verify", snapshot, digest)
                    retained = storage(snapshot)
                assert report["sha256"] == verified["sha256"] == digest
                assert (
                    report["files"] == retained["files"] and report["bytes"] == retained["logical"]
                )
                yield dict(
                    role=role,
                    pair=pair,
                    sha256=digest,
                    binary_sha256=binary,
                    storage=retained,
                    copy=copy,
                    verify=verify,
                    **observation,
                )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--block-device", type=block_device)
    parser.add_argument("--pairs", type=int, default=3)
    commands = parser.add_subparsers(dest="command", required=True)
    sync = commands.add_parser("sync")
    sync.add_argument("--writes", type=int, default=96)
    sync.set_defaults(run=sync_cost)
    copy = commands.add_parser("copy")
    copy.add_argument("prior", type=Path)
    copy.add_argument("candidate", type=Path)
    copy.add_argument("history", type=Path, help="synthetic --export-relocation directory")
    copy.set_defaults(run=copies)
    args = parser.parse_args()
    if not __debug__ or args.pairs < 1 or not 1 <= getattr(args, "writes", 1) <= 4096:
        parser.error("use assertions, positive pairs and 1 to 4096 writes")
    kind, options = (
        subprocess.check_output(
            ["findmnt", "-n", "-o", "FSTYPE,OPTIONS", "-T", args.scratch], text=True
        )
        .strip()
        .split(None, 1)
    )
    public = {
        "rw",
        "ro",
        "noatime",
        "relatime",
        "discard",
        "nodiscard",
        "compress",
        "compress-force",
        "ssd",
        "nospace_cache",
        "space_cache",
        "data",
        "commit",
        "barrier",
        "nobarrier",
        "nodatacow",
        "nodatasum",
    }
    filesystem = dict(
        type=kind, options=[v for v in options.split(",") if v.partition("=")[0] in public]
    )
    for result in args.run(args):
        print(
            json.dumps(
                dict(
                    schema="ghimera.storage-comparison/1",
                    trial=args.command,
                    filesystem=filesystem,
                    **result,
                )
            ),
            flush=True,
        )


if __name__ == "__main__":
    main()
