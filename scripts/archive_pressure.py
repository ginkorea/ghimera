"""Full and read-only filesystems during collection, publication, archival and cleanup."""

import argparse
import errno
import json
import os
import sqlite3
import sys
import time
from contextlib import closing, contextmanager
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from benchmark_archive_turnover import TURN, inventory, original, turnover, watches  # noqa: E402

ROOT = Path("/tmp/turnover")
LIMIT = 64 << 20
INODES = 1024


def check_disposable(root):
    info = os.statvfs(root)
    if not (
        __debug__
        and root.is_mount()
        and info.f_blocks * info.f_frsize == LIMIT
        and info.f_files == INODES
        and not any(root.iterdir())
        and os.environ.get("GHN_ARCHIVE_PRESSURE") == "1"
    ):
        raise RuntimeError("run only with the private mounts from check-archive-pressure.sh")


def free(root):
    info = os.statvfs(root)
    return info.f_frsize * info.f_bavail


@contextmanager
def exhausted(root, inodes):
    names = []
    try:
        try:
            if inodes:
                for i in range(INODES):
                    file = root / f".reserved-{i}"
                    file.touch(exist_ok=False)
                    names.append(file)
            else:
                file = root / ".reserved"
                with file.open("xb", buffering=0) as dest:
                    names.append(file)
                    os.posix_fallocate(dest.fileno(), 0, free(root))
                    dest.seek(0, os.SEEK_END)
                    dest.write(b"x")
        except OSError as exc:
            if exc.errno != errno.ENOSPC:
                raise
        else:
            raise AssertionError("expected real filesystem exhaustion")
        assert (os.statvfs(root).f_favail if inodes else free(root)) == 0
        yield
    finally:
        for file in names:
            file.unlink()


def readonly(root):
    # Remount inside a child namespace that ends with this single native call.
    return (
        "unshare",
        "--mount",
        "--propagation",
        "private",
        "bash",
        "-euc",
        'mount --bind "$1" "$1"; mount -o remount,bind,ro "$1"; test ! -w "$1"; shift; exec "$@"',
        "read-only",
        root,
    )


def pressure(b, config, watch, window, ids, recipient):
    output = b.root / "out"
    report = dict(before=free(output))
    latest = ids[-TURN["editions_per_window"] :]
    publisher = ("publish", "run", config)

    def reconcile():
        for delivery in latest:
            result = b.call("publish", "reconcile", config, delivery)[0]
            assert result["verified"] == 1

    if window == 0:
        return report
    if window <= 2:
        inodes = window == 2
        report["event"] = "spool_inodes" if inodes else "spool_space"
        with exhausted(output, inodes):
            b.page(TURN["url"], original(len(ids) + 1, args.seed).decode())
            (blocked,) = b.call(
                "run",
                *b.options(),
                "--publication",
                config,
                "--raw-store",
                "--run-id",
                TURN["run"].format(edition=len(ids) + 1),
                watch,
            )
            assert blocked["what"] == ("storage_inodes" if inodes else "storage_reserve"), blocked
    elif window <= 6:
        inodes = window % 2 == 0
        pack = window > 4
        report["event"] = ("archive_" if pack else "receiver_") + ("inodes" if inodes else "space")
        if pack:
            reconcile()
        with exhausted(recipient, inodes):
            (blocked,) = b.call(*publisher, code=1)
            q = blocked["publication"]
            if pack:
                assert blocked["maintenance"]["errors"] == 1 and q["archive"]["unconfirmed"] == 1
                assert q["archive"]["issues"][0]["reason"] == "recipient_unavailable", blocked
            else:
                assert q["pending"] == len(latest)
                assert q["oldest"][0]["reason"] == "recipient_unavailable", blocked
        if not pack:
            reconcile()
    elif window == 7:
        report["event"] = "writer_contention"
        with closing(sqlite3.connect(b.root / "state/watch-state.sqlite3")) as db:
            db.execute("BEGIN IMMEDIATE")
            start = time.monotonic()
            (blocked,) = b.call(*publisher, code=1)
            report["wait_seconds"] = time.monotonic() - start
            assert 4.9 <= report["wait_seconds"] < 15 and not blocked["ok"]
            db.rollback()
    elif window == 8:
        report["event"] = "read_only_spool"
        (blocked,) = b.call(*publisher, code=1, prefix=readonly(output))
        assert blocked["reason"] == "read_only_volume", blocked
    elif window == 9:
        report["event"] = "read_only_recipient"
        (blocked,) = b.call(*publisher, code=1, prefix=readonly(recipient))
        assert blocked["publication"]["pending"] == len(latest)
        reconcile()
    else:
        report["event"] = "delete_from_full_spool"
        with exhausted(output, False):
            (progress,) = b.call(*publisher)
            assert progress["maintenance"]["removed"] == len(latest) and free(output) > 0
        return report
    assert len(list(output.rglob("*.items.jsonl.gz"))) == len(latest)
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--seed", choices=TURN["concatenated_sha256"], default="edition")
    args = parser.parse_args()
    args.fault = None
    args.encoding = "parquet-zstd"
    args.input = "recipient"
    inventory()
    for path in [ROOT / "node/out", ROOT / "recipient"]:
        check_disposable(path)
    watches.BINARY = args.binary.resolve()
    drop = (
        "setpriv",
        "--no-new-privs",
        "--bounding-set=-all",
        "--inh-caps=-all",
        "--ambient-caps=-all",
        "--",
    )
    print(json.dumps(turnover(args, ROOT, pressure, drop)))
