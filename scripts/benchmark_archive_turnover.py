"""Measure a whole native turnover and restore, counting every child through exit."""

import argparse
import json
import os
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict
from pathlib import Path

from trial_cost import storage

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "native/tests"))
from archive_samples import ARCHIVE, TURN, inventory, original  # noqa: E402
from archive_turnover import collect, local_usage, recover  # noqa: E402
from archive_volume import policy as settings  # noqa: E402
from archive_volume import volume  # noqa: E402
from portable_trial import digest, enable, policy, watch_grant, watches  # noqa: E402


class Measured(watches.Bench):
    def __init__(self, folder, launcher):
        super().__init__(folder)
        self.launcher = launcher
        self.metrics = defaultdict(Counter)
        self.peaks = Counter()

    def call(self, *args, code=0, tool=None, event=None, prefix=()):
        kind = event or (
            args[1] if args[0] == "publish" else "collect" if args[0] == "run" else args[0]
        )
        metrics = self.metrics[kind]
        start = time.monotonic()
        with (
            os.fdopen(os.memfd_create("receipt"), "wb+") as out,
            os.fdopen(os.memfd_create("diagnostics"), "wb+") as err,
        ):
            cmd = [*prefix, *self.launcher, tool or watches.BINARY, *map(str, args)]
            env = {**os.environ, "GHN_FAULT": event} if tool else None
            with subprocess.Popen(cmd, stdout=out, stderr=err, env=env) as child:
                base = Path("/proc") / str(child.pid)
                while not os.waitid(os.P_PID, child.pid, os.WNOHANG | os.WEXITED | os.WNOWAIT):
                    self.peaks["fds"] = max(self.peaks["fds"], len(list((base / "fd").iterdir())))
                    for root in [self.root / "state", self.root / "out"]:
                        try:
                            self.peaks["active_" + root.name] = max(
                                self.peaks["active_" + root.name], storage(root)["allocated"]
                            )
                        except FileNotFoundError:
                            # The child renamed or unlinked a file during this sample.
                            continue
                    if time.monotonic() - start > 60:
                        child.kill()
                        raise TimeoutError(cmd[1])
                    time.sleep(0.004)
                for line in (base / "io").read_text().splitlines():
                    key, value = line.split(": ")
                    metrics[key] += int(value)
                _, rc, usage = os.wait4(child.pid, 0)
                child.returncode = os.waitstatus_to_exitcode(rc)
            self.peaks["rss_kib"] = max(self.peaks["rss_kib"], usage.ru_maxrss)
            metrics["cpu"] += usage.ru_utime + usage.ru_stime
            metrics["seconds"] += time.monotonic() - start
            metrics["invocations"] += 1
            out.seek(0)
            err.seek(0)
            assert child.returncode == code, (
                cmd[1],
                child.returncode,
                err.read(400),
                out.read(400),
            )
            if code < 0:
                return []
            results = [json.loads(row) for row in out]
            assert results, (cmd[1], err.read(400))
            return results


def interfere(b, args, window, config, data, ids, recipient, stream):
    run = ("publish", "run", config)
    keep = local_usage(b.root)
    if window == 1:
        detached = recipient.with_name("detached")
        recipient.rename(detached)
        failed = b.call(*run, code=1)[0]
        assert failed.get("publication", {}).get("pending") == TURN["editions_per_window"], failed
        assert failed["publication"]["oldest"][0]["reason"] == "recipient_unavailable"
        recipient_missing = not recipient.exists()
        detached.rename(recipient)
        assert recipient_missing
        for ticket in ids[-TURN["editions_per_window"] :]:
            b.call("publish", "reconcile", config, ticket)
    elif window in (2, 3):
        narrowed = dict(data, archive={k: v for k, v in data["archive"].items() if k != "retire"})
        enable(b, narrowed)
        b.call(*run)
        assert list((b.root / "out").rglob("*.items.jsonl.gz"))
        enable(b, data)
        if window == 3:
            last = b.call("publish", "archive-receipts", config, "news", 0)[0]["batches"][-1]
            seal = json.loads(
                (stream / f"archive/v1/complete/{last['archive_sha256']}.json").read_bytes()
            )
            table = stream / seal["key"]
            good = table.read_bytes()
            table.write_bytes(b"X" * len(good))
            assert b.call(*run, code=1)[0]["maintenance"]["errors"] == 1
            assert list((b.root / "out").rglob("*.items.jsonl.gz"))
            table.write_bytes(good)
    elif window == 4:
        scratch = b.root / "out/temporary.tmp"
        scratch.write_bytes(os.urandom(TURN["max_allocated_after_drain"]))
        assert (
            b.call("publish", "status", config)[0]["publication"]["volumes"][0]["reason"]
            == "storage_bytes"
        )
        b.page(TURN["url"], original(len(ids) + 1, args.seed).decode())
        (refusal,) = b.call(
            "run",
            *b.options(),
            "--native-only",
            "--raw-store",
            "--publication",
            config,
            "--run-id",
            f"edition-{len(ids) + 1}",
            b.root / "specs/harbour.toml",
        )
        assert refusal["what"] == "storage_bytes"
        scratch.unlink()
    elif window in (5, 6, 7, 8, 9, 10):
        event = (
            "after-archive-seal",
            "after-archive-member",
            "after-archive-manifest",
            "after-retirement-intent",
            "after-retirement-unlink",
            "after-retirement-sync",
        )[window - 5]
        b.call(*run, tool=args.fault, event=event, code=-9)
        return
    if window:
        assert local_usage(b.root)["files"] >= keep["files"]


def turnover(args, folder, pressure=None, launcher=()):
    root = folder / "node"
    root.mkdir(mode=0o700, exist_ok=bool(pressure))
    recipient = folder / "recipient"
    recipient.mkdir(mode=0o700, exist_ok=bool(pressure))
    b = Measured(root, launcher)
    watch = b.watch(TURN["watch"], extra="[sites.extraction]\nmin_body_chars=1")
    dest = [dict(id="news", directory=str(recipient))]
    archive = dict(settings(True), encoding=args.encoding, input=args.input)
    limits = (
        [volume()] if not pressure else [volume(stores=[key], id=key) for key in ("state", "out")]
    )
    data = policy(root, "a", dest, [watch_grant(b, watch)], archive=archive, volumes=limits)
    config = enable(b, data)
    stream = recipient / "portable/v1/a/news"
    samples = []
    ids = []
    for window in range(TURN["warmup"] + TURN["windows"]):
        for _ in range(TURN["editions_per_window"]):
            ids.append(collect(b, watch, config, len(ids) + 1, args.seed))
        peak = local_usage(root)
        eligible = sum(p.stat().st_blocks * 512 for p in (root / "out").rglob("*.gz"))
        space = {}
        if pressure:
            space = pressure(b, config, watch, window, ids, recipient)
        if args.fault:
            interfere(b, args, window, config, data, ids, recipient, stream)
        result = b.call("publish", "run", config)[0]
        summary = result["publication"]
        assert summary["queues_empty"] and not summary["archive"]["issues"]
        assert summary["archive"]["retired"] == summary["archive"]["deliveries"] == len(ids)
        assert not list((root / "out").rglob("*.gz"))
        online = b.call("publish", "status", config)[0]["publication"]
        resident = local_usage(root)
        assert resident["files"] <= TURN["max_files_after_drain"]
        assert resident["allocated"] <= TURN["max_allocated_after_drain"]
        assert not any(item["pressure"] for item in online["volumes"])
        if pressure:
            free = os.statvfs(root / "out")
            space["freed"] = free.f_bavail * free.f_frsize - space["before"]
            assert space["freed"] == eligible, (space, eligible)
        samples.append(
            dict(
                window=window,
                peak=peak,
                resident=resident,
                online=sum(item["allocated_bytes"] for item in online["volumes"]),
                physical=space,
                reusable=online["reusable_bytes"],
                unlinked=eligible,
                destination=storage(recipient),
            )
        )
    receipts = b.call("publish", "archive-receipts", config, "news", 0)[0]["batches"]
    assert len(receipts) == len(samples) and len(set(ids)) == TURN["expected"]["delivery_keys"]
    before = {p: p.stat().st_mtime_ns for p in stream.rglob("*") if p.is_file()}
    idle = b.call("publish", "run", config)[0]
    assert not idle["verified"] and not idle["maintenance"]["records"]
    assert before == {p: p.stat().st_mtime_ns for p in stream.rglob("*") if p.is_file()}
    assert sum(m["unlinked"] for m in samples) > 3 * TURN["max_allocated_after_drain"]
    root.rename(folder / "disconnected")
    assert not root.exists()
    restored = folder / "restore/a/news"
    restored.parent.mkdir(mode=0o700, parents=True)
    for rec in reversed(receipts):
        (r,) = b.call(
            "publish", "archive-verify", stream, rec["archive_sha256"], "--restore", restored
        )
        assert r["records"] == r["originals"] == TURN["editions_per_window"]
    assert recover(stream, ids, args.seed) == recover(restored, ids, args.seed)
    assert b.call("publish", "verify", restored)[0]["records"] == len(ids)
    assert b.peaks["fds"] <= TURN["max_fds"] and b.peaks["rss_kib"] < TURN["max_rss_kib"]
    return dict(
        binary=digest(watches.BINARY.read_bytes()),
        encoding=args.encoding,
        input=args.input,
        interrupted=bool(args.fault),
        pressure=bool(pressure),
        seed=args.seed,
        originals=len(ids),
        source_bytes=TURN["source_bytes"],
        samples=samples,
        metrics=b.metrics,
        peaks=b.peaks,
        table_bytes=sum(x["bytes"] for x in receipts),
        expanded_bytes=sum(x["expanded_bytes"] for x in receipts),
        restored=storage(restored),
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    parser.add_argument("--encoding", choices=ARCHIVE["encodings"], default="parquet-zstd")
    parser.add_argument("--input", choices=("direct", "recipient"), default="recipient")
    parser.add_argument("--seed", choices=TURN["concatenated_sha256"], default="edition")
    parser.add_argument("--fault", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("keep all assertions enabled")
    inventory()
    watches.BINARY = args.binary.resolve()
    with tempfile.TemporaryDirectory() as tmp:
        print(json.dumps(turnover(args, Path(tmp))))
