"""Pressure gates new work, never hides the receiver or inhibits a safe drain."""

import argparse
import contextlib
import os
import shutil
import tempfile
from pathlib import Path

from archive_samples import TURN
from archive_trial import expect, installation, options
from control_fixtures import request, service
from portable_trial import deliver, enable, watches, write_policy


def volume(**changes):
    return dict(
        {
            "id": "local",
            "stores": ["state", "out"],
            "workspace_bytes": TURN["workspace_bytes"],
            "min_free_bytes": TURN["min_free_bytes"],
            "min_free_inodes": TURN["min_free_inodes"],
            "max_bytes": TURN["max_allocated_after_drain"],
            "max_files": TURN["max_files_after_drain"],
        },
        **changes,
    )


def policy(automatic=False):
    return options(
        "parquet-zstd",
        automatic=automatic,
        flush_seconds=0,
        max_entries=TURN["max_deliveries_per_pass"],
        max_rows=TURN["max_rows"],
        max_file_bytes=TURN["max_file_bytes"],
        retire=dict(grants=[TURN["grant"]], automatic=automatic, min_age_seconds=0),
    )


def pressure():
    with (
        contextlib.ExitStack() as scratch,
        tempfile.TemporaryDirectory() as folder,
        installation(folder, policy()) as (b, watch, config, data),
    ):
        for settings, reason in [
            ([volume(stores=["out"])], "unaccounted_store"),
            ([volume(stores=["state", "state"])], "invalid_storage_store"),
            ([volume(reserve_files=TURN["max_files_after_drain"])], "invalid_storage_reserve"),
        ]:
            write_policy(config, dict(data, volumes=settings))
            expect(b, reason, "prepare", config)
        healthy = dict(data, volumes=[volume()])
        enable(b, healthy)
        deliver(b, config, watch, "one", 1)
        (status,) = b.call("publish", "status", config)
        (initial,) = status["publication"]["volumes"]
        fixed = bool(os.statvfs(b.root).f_files)
        assert initial["fixed_inode_pool"] is fixed and ("free_inodes" in initial) is fixed
        alias = volume(extra={"cache": str(b.root / "state")})
        enable(b, dict(data, volumes=[alias]))
        (status,) = b.call("publish", "status", config)
        (aliased,) = status["publication"]["volumes"]
        assert (
            aliased["files"] == initial["files"]
            and aliased["sqlite_bytes"] == initial["sqlite_bytes"]
        )
        for settings, reason in [
            (volume(max_bytes=4096), "storage_bytes"),
            (volume(max_files=1), "storage_files"),
            (volume(workspace_bytes=1 << 50), "storage_reserve"),
            (volume(min_free_inodes=(1 << 40) - 1), "storage_inodes"),
        ]:
            volumes = [settings]
            if reason == "storage_inodes" and not fixed:
                # Btrfs allocates inodes dynamically. Exercise an actual fixed pool as well.
                pool = scratch.enter_context(tempfile.TemporaryDirectory(dir="/dev/shm"))
                assert os.statvfs(pool).f_files
                volumes.append(
                    dict(
                        settings,
                        id="scratch",
                        stores=[],
                        extra={"spool": pool},
                        min_free_bytes=0,
                        workspace_bytes=0,
                    )
                )
            enable(b, dict(data, volumes=volumes))
            (status,) = b.call("publish", "status", config)
            measured = status["publication"]["volumes"]
            usage, blocked_volume = measured[0], measured[-1]
            if len(volumes) == 2:
                assert not usage["pressure"] and blocked_volume["fixed_inode_pool"]
            assert blocked_volume["pressure"] and blocked_volume["reason"] == reason, measured
            assert usage["sqlite_bytes"] > 0 and usage["allocated_bytes"] >= usage["sqlite_bytes"]
            assert usage["files"] > 1 and usage["logical_bytes"] > 0
            b.page(TURN["url"], "<h1>Updated</h1><article>New evidence.</article>")
            (blocked,) = b.call(
                "run",
                *b.options(),
                "--raw-store",
                "--publication",
                config,
                "--run-id",
                "two",
                watch,
            )
            assert blocked["event"] == "error" and blocked["what"] == reason
            assert len(b.delivered()) == 1
        assert b.call("publish", "run", config)[0]["verified"] == 1
        enable(b, healthy)
        deliver(b, config, watch, "two", 2)
        assert [1, 2] == sorted(row["version"] for row in b.delivered())
        b.call("publish", "run", config)
        out = b.root / "out"
        moved = out.with_name("detached")
        out.rename(moved)
        out.mkdir(mode=0o700)
        shutil.copyfile(moved / ".ghimera-producer", out / ".ghimera-producer")
        (out / ".ghimera-producer").chmod(0o600)
        expect(b, "approval_changed", "check", config)
        assert not list(out.rglob("*.gz"))


def operations(binary):
    with (
        tempfile.TemporaryDirectory() as folder,
        installation(folder, policy()) as (b, watch, config, data),
    ):
        enable(b, dict(data, volumes=[volume()]))
        deliver(b, config, watch, "operator", 1)
        b.call("publish", "run", config)
        sock = b.root / "control"
        cmd = [
            binary,
            "api",
            "--socket",
            sock,
            "--specs",
            b.root / "specs",
            "--allow-sources",
            TURN["source"],
            "--publication",
            config,
            *b.options(),
            "--raw-store",
            "--native-only",
        ]
        with service(cmd, sock):
            report = request(sock, "operations")["publication"]
            assert not report["volumes"][0]["pressure"] and report["reusable_bytes"] >= 0
            params = dict(destination="news", after=0)
            prefix = "operations/publication/"
            for action in ("archive", "retire"):
                preview = request(sock, prefix + action, params)
                assert not preview["applied"]
                request(sock, prefix + action, dict(params, apply_sha256="0" * 64), 409)
                result = request(
                    sock, prefix + action, dict(params, apply_sha256=preview["review_sha256"])
                )
                assert result["applied"] and result["archive_sha256"] == preview["archive_sha256"]
            (receipt,) = request(sock, prefix + "receipts", params)["batches"]
            assert receipt["archive_sha256"] == preview["archive_sha256"]
            assert request(sock, "operations")["publication"]["archive"]["retired"] == 1
            assert not list((b.root / "out").rglob("*.gz"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    watches.BINARY = parser.parse_args().binary.resolve()
    pressure()
    operations(watches.BINARY)
