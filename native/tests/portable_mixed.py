"""Two-volume synthetic deployment with independent supervisors and a legacy watch."""

import argparse
import asyncio
import contextlib
import gzip
import json
import os
import shutil
import signal
import sqlite3
import subprocess
import sys
import tempfile
from pathlib import Path

import test_watch_command as watches
from control_fixtures import wait_until
from portable_trial import INVENTORY, SHARED, enable, objects, policy, watch_grant
from portable_upgrade import inspect

URL = "https://one.test/a"


def python_watch(directory):
    # These imports and the synthetic transport only run in the incumbent environment.
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests"))
    from test_watch import HTML, ROBOTS_OK, Clock, DirectoryWatchSink, Site, WatchSpec, runner

    clock = Clock()
    site = Site(clock, {"https://one.test/robots.txt": ROBOTS_OK})
    watch, state = runner(directory, site, clock)
    spec = WatchSpec.from_toml(directory / "specs/harbour.toml")
    sink = DirectoryWatchSink(directory / "watches")
    try:
        for i, edition in enumerate("XXY"):
            site.pages[URL] = (200, HTML, SHARED["original"].format(edition=edition).encode())
            receipt, items = asyncio.run(watch.run(spec, f"edition{i}"))
            sink.write(receipt, items, durable=True)
            assert (
                not receipt.refusals
                and (receipt.items_new, receipt.items_unchanged, receipt.items_changed)
                == ((1, 0, 0), (0, 1, 0), (0, 0, 1))[i]
            )
            clock.now += 3600
    finally:
        state.close()


def setup(root, name, remote=None):
    folder = root / name
    folder.mkdir(mode=0o700)
    b = watches.Bench(folder)
    (b.root / "out").mkdir(mode=0o700)
    (b.root / "watches").mkdir(mode=0o700)
    b.page(URL, SHARED["original"].format(edition="X"))
    a = b.watch("harbour", schedule="* * * * *")
    if name == "legacy":
        return b, a
    second = b.watch("forest", host="two.test", source="web_news", schedule="* * * * *")
    other = "https://two.test/b"
    b.page(other, SHARED["original"].format(edition="Z"))
    second.write_text(
        second.read_text().replace(
            'kind = "item" }]', f'kind = "item" }}, {{ url = "{other}",kind="item" }}]'
        )
    )
    (b.root / "prefixes").write_text(json.dumps({"web_news": "regional/"}))
    if remote is None:
        return b, None
    targets = [
        dict(id=label, directory=str(remote), prefix="shared/")
        for label in ("public", "restricted")
    ]
    grants = [
        watch_grant(b, a, "public"),
        dict(watch_grant(b, second, "restricted"), originals="digest"),
    ]
    config = enable(b, policy(b.root, name, targets, grants, poll_seconds=1, retry_seconds=1))
    return b, config


def command(binary, b, config, cap=2):
    args = [
        binary,
        "serve",
        *b.options(),
        "--specs",
        b.root / "specs",
        "--allow-sources",
        "outlet_fetch,web_news",
        "--parallel-standing-sources",
        "--checkpoint-standing-on-stop",
        "--native-only",
        "--raw-store",
        "--daily-cap",
        str(cap),
        "--source-prefixes",
        b.root / "prefixes",
        "--once",
    ]
    if config is not None:
        args.extend(["--publication", config])
    return args


def run_child(*args):
    return subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def finish(proc, success=True):
    try:
        stdout, stderr = proc.communicate(timeout=40)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.communicate()
        raise
    if success:
        assert proc.returncode == 0, (stdout, stderr)
    else:
        assert proc.returncode != 0, (stdout, stderr)
    return [json.loads(line) for line in stdout.splitlines()]


def receipts(proc, expect):
    rows = finish(proc)
    results = {r["watch_id"]: r["feed"] for r in rows if "feed" in r}
    assert set(results) == {"harbour", "forest"}, rows
    assert [results[k]["written"] for k in ("harbour", "forest")] == list(expect), results
    return results


def compare(binary, root, name):
    b, _ = setup(root, name)
    capped = receipts(run_child(*command(binary, b, None, 1)), (1, 1))
    assert capped["forest"]["delivery_pending"]
    assert not receipts(run_child(*command(binary, b, None)), (0, 1))["forest"]["delivery_pending"]
    receipts(run_child(*command(binary, b, None)), (0, 0))
    b.page(URL, SHARED["original"].format(edition="Y"))
    receipts(run_child(*command(binary, b, None)), (1, 0))
    rows = b.delivered()
    assert len(rows) == 4
    return sorted(
        (r["item_id"], r["version"], r["watch"]["body_sha256"], r["record_source"], r["text"])
        for r in rows
    )


def status(b, c):
    return b.call("publish", "status", c)[0]["publication"]


@contextlib.contextmanager
def publisher(binary, b, c):
    child = run_child(binary, "publish", "serve", c)
    try:
        wait_until(lambda: status(b, c), lambda info: info["pending"] == 0, timeout=20)
        (busy,) = b.call("publish", "run", c, code=1)
        assert busy["reason"] == "publisher_busy"
        yield child
    finally:
        if child.poll() is None:
            child.terminate()
            finish(child)
        else:
            assert child.returncode in (-signal.SIGKILL, 137), child.returncode


def volume_trial(binary, b, c, unaffected):
    # The state and spool can disappear separately. Neither may be re-created.
    for folder in ("state", "out"):
        path = b.root / folder
        displaced = b.root / ("old-" + folder)
        path.rename(displaced)
        try:
            finish(run_child(*command(binary, b, c)), False)
            assert not path.exists()
            path.mkdir(mode=0o700)
            finish(run_child(*command(binary, b, c)), False)
            assert not list(path.iterdir())
            path.rmdir()
            if folder == "state":
                # Reaching the previous cap defers this edit even while its neighbour is offline.
                assert receipts(run_child(*command(binary, *unaffected)), (0, 0))["harbour"][
                    "delivery_pending"
                ]
                receipts(run_child(*command(binary, *unaffected, 3)), (1, 0))
        finally:
            displaced.rename(path)
        path.chmod(0o500)
        try:
            finish(run_child(*command(binary, b, c)), False)
        finally:
            path.chmod(0o700)
    receipts(run_child(*command(binary, b, c, 3)), (1, 0))


def python_receipts(b, path, prior):
    from ghimera.watch_types import WatchItem, WatchRunReceipt

    (database,) = list((b.root / "state").glob("*.sqlite3"))
    before = database.read_bytes()
    options = ("--watch-out", b.root / "watches")
    missing = inspect(b, path, prior, *options)["sources"]["outlet_fetch"]
    assert missing["uncertain"] == 3
    # Independently scheduled prior route. No interpreter enters the native image.
    subprocess.run(["cp", "-R", str(b.root / "watches") + "/.", prior], check=True, timeout=10)
    info = inspect(b, path, prior, *options)
    assert info["ready_to_switch"] and info["sources"]["outlet_fetch"]["verified_deliveries"] == 3
    assert database.read_bytes() == before
    with contextlib.closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True)) as db:
        assert not db.execute("SELECT 1 FROM sqlite_schema WHERE name='native_control'").fetchone()
    items = []
    for receipt in sorted(prior.rglob("*.receipt.json")):
        r = WatchRunReceipt.model_validate_json(receipt.read_bytes())
        if r.items_file:
            items.append(WatchItem.model_validate_json((prior / r.items_file).read_bytes()))
    assert [i.version for i in items] == [1, 2]
    first = next(prior.rglob("*.items.jsonl"))
    raw = first.read_bytes()
    first.write_bytes(b"?" * len(raw))
    assert inspect(b, path, prior, *options)["sources"]["outlet_fetch"]["uncertain"] == 1
    first.write_bytes(raw)
    return [i.body_sha256 for i in items]


def readback(binary, remote, identities, expected):
    for name in identities:
        public = expected + ([SHARED["sha256"]["Z"]] if name in {"alpha", "bravo"} else [])
        for channel in ("public", "restricted"):
            stream = remote / "shared/portable/v1" / name / channel
            check = json.loads(
                subprocess.check_output([binary, "publish", "verify", stream], timeout=20)
            )
            assert (
                check["records"]
                == check["deliveries"]
                == (len(public) if channel == "public" else 2)
            )
            assert check["originals"] == (len(public) if channel == "public" else 0)
            found = []
            for path in sorted((stream / "complete").glob("*.json")):
                m = json.loads(path.read_bytes())
                parts = objects(stream, m)
                key = m["objects"][0]["name"]
                row = json.loads(gzip.decompress(parts[key]))
                if channel == "restricted":
                    assert key.startswith("regional/web_news/") and len(parts) == 1
                else:
                    assert key.startswith("external/outlet_fetch/") and len(parts) == 2
                    found.append(row["watch"]["body_sha256"])
            if channel == "public":
                assert found == public


def mixed(current, previous, primary, secondary):
    watches.BINARY = current
    assert primary.stat().st_dev != secondary.stat().st_dev, "two test filesystems required"
    assert compare(previous, primary, "incumbent") == compare(current, secondary, "replacement")
    prior = primary / "old-recipient"
    remote = secondary / "receiver"
    for folder in prior, remote:
        folder.mkdir(mode=0o700)
    old, recipe = setup(primary, "legacy")
    legacy = run_child(sys.executable, Path(__file__), "--legacy", old.root)
    hosts = [
        setup(root, name, remote)
        for root, name in [(primary, "alpha"), (secondary, "bravo"), (primary, "charlie")]
    ]
    first = [run_child(*command(current, b, c, 1)) for b, c in hosts]
    for child in first:
        assert receipts(child, (1, 1))["forest"]["delivery_pending"]
    finish(legacy)
    expected = python_receipts(old, recipe, prior)
    assert expected == [SHARED["sha256"][k] for k in ("X", "Y")]
    with contextlib.ExitStack() as services:
        publishers = [services.enter_context(publisher(current, b, c)) for b, c in hosts]
        for b, _ in hosts:
            b.page(URL, SHARED["original"].format(edition="Y"))
        publishers[0].kill()
        publishers[0].wait(timeout=5)
        # Abort the collector while it is blocked on a synthetic page, leaving the publisher alone.
        b, c = hosts[2]
        page = b.root / "bodies" / b.pages[URL]["body"]
        body = page.read_bytes()
        page.unlink()
        os.mkfifo(page, 0o600)
        child = run_child(*command(current, b, c))

        def writer():
            try:
                return os.open(page, os.O_WRONLY | os.O_NONBLOCK)
            except OSError:
                return None

        fd = wait_until(writer, lambda f: f is not None)
        try:
            finish(run_child(*command(current, b, c)), False)
            child.kill()
            child.wait(timeout=5)
        finally:
            os.close(fd)
            page.unlink()
            page.write_bytes(body)
        for b, c in hosts:
            result = {
                r["watch_id"]: r["feed"]
                for r in finish(run_child(*command(current, b, c)))
                if "feed" in r
            }
            assert result["harbour"]["written"] == 1 and not result["forest"]["delivery_pending"]
            assert len(b.delivered()) == 4
        assert status(*hosts[0])["pending"] == 2
        with publisher(current, *hosts[0]):
            assert status(*hosts[0])["pending"] == 0
        for b, c in hosts[1:]:
            wait_until(lambda b=b, c=c: status(b, c), lambda p: p["pending"] == 0)
    # One installation under maintenance must not block the others.
    for b, _ in hosts[:2]:
        b.page(URL, SHARED["original"].format(edition="Z"))
    volume_trial(current, *hosts[1], hosts[0])
    assert status(*hosts[0])["pending"] == status(*hosts[1])["pending"] == 1
    for b, c in hosts:
        (drain,) = b.call("publish", "run", c)
        assert drain["publication"]["pending"] == 0
        shutil.rmtree(b.root)
    readback(current, remote, ["alpha", "bravo", "charlie"], expected)
    return dict(
        **INVENTORY["migration"],
        legacy_receipts=3,
        legacy_versions=2,
        verified_deliveries=14,
        deferred_then_drained=2,
    )


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--legacy":
        python_watch(Path(sys.argv[2]))
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("current")
        parser.add_argument("previous")
        parser.add_argument("--primary", type=Path, default=Path.cwd())
        parser.add_argument("--secondary", type=Path, default=Path("/tmp"))
        args = parser.parse_args()
        with (
            tempfile.TemporaryDirectory(dir=args.primary) as root,
            tempfile.TemporaryDirectory(dir=args.secondary) as second,
        ):
            print(json.dumps(mixed(args.current, args.previous, Path(root), Path(second))))
