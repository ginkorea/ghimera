"""Exercise migration and rollback using separate installations and a real old executable."""

import argparse
import gzip
import json
import os
import shutil
import signal
import subprocess
from pathlib import Path
from unittest.mock import patch

import test_watch_command as watches
from control_fixtures import wait_until
from control_resilience import fenced, maintenance, refused, rollback_readers
from portable_trial import SHARED, deliver, enable, objects, policy, watch_grant, write_policy
from test_service_command import fixture

SOURCE = "outlet_fetch"
CUTS = (
    "transfer",
    "publication-queue",
    "archive-batch",
    "publication-intent",
    "stream-owner",
    "recipient-payload",
    "completion",
    "publication-exposed",
    "publication-verified",
)


def cut(tool, point, *arguments):
    done = subprocess.run(
        [tool, *arguments], capture_output=True, env=dict(os.environ, GHN_FAULT=point), timeout=20
    )
    assert done.returncode == -signal.SIGKILL, (point, done.returncode, done.stdout, done.stderr)


def inspect(b, recipe, prior, *options):
    (state,) = b.call(
        "preflight",
        "--inspect-state",
        b.root / "state",
        "--out",
        b.root / "out",
        "--prior-out",
        prior,
        "--allow-sources",
        SOURCE,
        "--decisions",
        b.root / "decisions.toml",
        "--raw-store",
        *options,
        recipe,
    )
    return state["migration"]


def legacy(b, binary, recipe, remote):
    watches.BINARY = binary
    (first,) = b.call("run", *b.options(), "--raw-store", recipe)
    b.page("https://one.test/a", SHARED["original"].format(edition="X"))
    (second,) = b.call("run", *b.options(), "--raw-store", recipe)
    assert first["feed"]["written"] == second["feed"]["written"] == 1
    spool = b.root / "out"
    prior = Path(first["feed"]["batches"][0]["keys"][0]["key"])
    for name in [prior, *[i.relative_to(spool) for i in (spool / "external/raw").rglob("*.gz")]]:
        (remote / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(spool / name, remote / name)
    (spool / ".shipped" / prior).parent.mkdir(parents=True)
    (spool / prior).rename(spool / ".shipped" / prior)
    return prior


def transfer(b, config, apply=False):
    args = ("publish", "transfer", config, SOURCE)
    (report,) = b.call(*args)
    assert report["applicable"], report
    if apply:
        (result,) = b.call(*args, "--apply", report["review_sha256"])
        assert result.pop("applied") and result == {
            k: v for k, v in report.items() if k != "applied"
        }
    return report


def migration(current, old, fault, point):
    with watches.bench() as b:
        remote = b.root / "receiver"
        remote.mkdir(mode=0o700)
        recipe = b.watch("harbour")
        prior = legacy(b, old, recipe, remote)
        watches.BINARY = current
        spool = b.root / "out"
        good = (remote / prior).read_bytes()
        (remote / prior).write_bytes(b"x" * len(good))
        damaged = inspect(b, recipe, remote)
        assert not damaged["ready_to_switch"] and damaged["sources"][SOURCE]["uncertain"] == 1
        (remote / prior).write_bytes(good)
        initial = inspect(b, recipe, remote)
        source = initial["sources"][SOURCE]
        assert (
            not initial["ready_to_switch"]
            and source["verified_deliveries"] == source["unshipped_batches"] == 1
            and not source["uncertain"]
        )
        c = enable(
            b,
            policy(
                b.root,
                "migrating",
                [dict(id="news", directory=str(remote))],
                [watch_grant(b, recipe)],
            ),
        )
        (bad,) = b.call("publish", "transfer", c, SOURCE, "--apply", "0" * 64, code=1)
        assert bad["reason"] == "transfer_review_required"
        review = transfer(b, c)
        assert review["admit"] == 1 and review["archive"] == 0
        if point.endswith(("transfer", "publication-queue")):
            cut(fault, point, "publish", "transfer", c, SOURCE, "--apply", review["review_sha256"])
        (status,) = b.call("publish", "status", c)
        if not status["publication"]["pending"]:
            assert transfer(b, c, True)["admit"] == 1
        else:
            assert point.startswith("after-")
        (held,) = b.call("publish", "transfer", c, SOURCE)
        assert not held["applicable"] and not held["ready_to_switch"]
        if point.endswith(
            (
                "publication-intent",
                "stream-owner",
                "recipient-payload",
                "named-sync",
                "completion",
                "publication-exposed",
                "publication-verified",
            )
        ):
            cut(fault, point, "publish", "run", c)
        (drain,) = b.call("publish", "run", c)
        assert not list(remote.rglob(".ghimera-object-*"))
        assert drain["publication"]["pending"] == 0
        pending = transfer(b, c)
        assert pending["archive"] == 1 and not pending["admit"] and not pending["ready_to_switch"]
        if point.endswith("archive-batch"):
            cut(fault, point, "publish", "transfer", c, SOURCE, "--apply", pending["review_sha256"])
        if not transfer(b, c)["ready_to_switch"]:
            assert transfer(b, c, True)["archive"] == 1
        assert transfer(b, c)["ready_to_switch"]
        published = deliver(b, c, recipe, "changed", "Y")
        (drain,) = b.call("publish", "run", c)
        assert drain["verified"] == 1
        complete = transfer(b, c, True)
        assert complete["archive"] == 1 and not complete["admit"]
        assert transfer(b, c)["ready_to_switch"]
        stream = remote / "portable/v1/migrating/news"
        b.call("publish", "verify", stream, "--through", "2")
        deliveries = [
            json.loads(p.read_text()) for p in sorted((stream / "complete").glob("*.json"))
        ]
        assert len(deliveries) == 2 and deliveries[-1]["delivery_id"] == published
        items = [json.loads(gzip.decompress(good))]
        for m in deliveries:
            items.append(json.loads(gzip.decompress(objects(stream, m)[m["objects"][0]["name"]])))
        assert [r["version"] for r in items] == [1, 2, 3] and len(
            {r["item_id"] for r in items}
        ) == 1
        assert len(list((spool / ".shipped").rglob("*.items.jsonl.gz"))) == 3
        with fenced(b) as root:
            proof = maintenance(current, "bundle", "audit", root)
            assert proof["publication"]["verified"] == proof["publication"]["checked_local"] == 2
            assert proof["checked_raw_links"] == 3
            archived = root / "out/.shipped" / deliveries[-1]["objects"][0]["name"]
            data = archived.read_bytes()
            conflict = root / "out" / deliveries[-1]["objects"][0]["name"]
            conflict.write_bytes(data)
            refused(current, "audit", root)
            conflict.unlink()
            archived.write_bytes(b"x" * len(data))
            refused(current, "audit", root)
            archived.write_bytes(data)
        rollback_readers(current, b.root / "state")
        watches.BINARY = old
        (unchanged,) = b.call("run", *b.options(), "--raw-store", recipe)
        assert unchanged["feed"]["written"] == 0
        b.page("https://one.test/a", SHARED["original"].format(edition="Z"))
        (edited,) = b.call("run", *b.options(), "--raw-store", recipe)
        (new,) = edited["feed"]["batches"]
        (live,) = list((spool / "external").rglob("*.items.jsonl.gz"))
        assert (
            live == spool / new["keys"][0]["key"]
            and json.loads(gzip.decompress(live.read_bytes()))["version"] == 4
        )
        watches.BINARY = current
        again = inspect(b, recipe, remote, "--publication", c)["sources"][SOURCE]
        assert (
            again["verified_deliveries"] == 3
            and again["unshipped_batches"] == 1
            and again["uncertain"] == 0
        )


def revoke_during_publication(current, fault, named):
    watches.BINARY = current
    with watches.bench() as b:
        remote = b.root / "receiver"
        remote.mkdir(mode=0o700)
        recipe = b.watch("review")
        policy_data = policy(
            b.root, "sender", [dict(id="news", directory=str(remote))], [watch_grant(b, recipe)]
        )
        config = enable(b, policy_data)
        receipt = deliver(b, config, recipe, "start", "X")
        barrier = b.root / "pending-link"
        environment = dict(
            os.environ,
            GHN_FAULT="stall-named-copy" if named else "stall-copy",
            GHN_BARRIER=str(barrier),
        )
        stream = remote / "portable/v1/sender/news"
        with subprocess.Popen(
            [fault, "publish", "run", config],
            env=environment,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        ) as worker:
            wait_until(lambda: barrier.exists() or worker.poll() is not None, bool)
            assert worker.poll() is None
            try:
                assert bool(list(stream.rglob(".ghimera-object-*"))) == named
                revised = b.root / "revised"
                write_policy(revised, dict(policy_data, grants=[]))
                revised.replace(config)
            finally:
                barrier.rmdir()
            out, err = worker.communicate(timeout=12)
            assert worker.returncode == 1 and not err, (out, err)
        oldest = json.loads(out)["publication"]["oldest"]
        assert len(oldest) == 1 and oldest[0]["reason"] == "approval_changed", oldest
        assert oldest[0]["delivery_id"] == receipt
        assert not list((stream / "objects").glob("*/*")) and not (stream / "complete").exists()
        write_policy(config, policy_data)
        (resumed,) = b.call("publish", "reconcile", config, receipt)
        assert resumed["verified"] == 1 and resumed["publication"]["pending"] == 0
        (result,) = b.call("publish", "verify", stream)
        assert result["records"] == result["deliveries"] == result["originals"] == 1


def private_stall(fault):
    with fixture(fault) as f:
        barrier = f.root / "holding-private-write"
        f.settings("[jobs]\nmax_active_jobs=2\n")
        for name in ("one", "two"):
            f.free(name)
        with (
            patch.dict(os.environ, GHN_FAULT="stall-private", GHN_BARRIER=str(barrier)),
            f.running(),
        ):
            first = f.mission("one")
            wait_until(barrier.exists, bool)
            try:
                other = f.mission("two")
                f.reach(other, "completed")
                f.items(other)
                assert f.http("GET", "/v1/collections/" + first["id"])["state"] == "running"
            finally:
                barrier.rmdir()
            f.reach(first, "completed")
            f.items(first)
        audited = maintenance(fault, "audit", f.root / "state")
        assert audited["checked_originals"] == 4 and audited["pending_deliveries"] == 0


def queued(current, old):
    with watches.bench() as b:
        watches.BINARY = old
        recipe = b.watch("queued")
        out = b.root / "out"
        out.mkdir(mode=0o700)
        remote = b.root / "receiver"
        remote.mkdir(mode=0o700)
        blocked = out / "external"
        blocked.write_text("outage")
        (failed,) = b.call("run", *b.options(), recipe)
        assert failed["feed"]["delivery_pending"]
        watches.BINARY = current
        assert inspect(b, recipe, remote)["sources"][SOURCE]["queued_records"] == 1
        blocked.unlink()
        c = enable(
            b,
            policy(
                b.root,
                "upgrade",
                [dict(id="news", directory=str(remote))],
                [watch_grant(b, recipe)],
            ),
        )
        (review,) = b.call("publish", "transfer", c, SOURCE)
        assert not review["applicable"]
        rollback_readers(current, b.root / "state")
        watches.BINARY = old
        (drain,) = b.call("run", *b.options(), recipe)
        assert drain["feed"]["written"] == 1
        watches.BINARY = current
        assert inspect(b, recipe, remote)["sources"][SOURCE]["unshipped_batches"] == 1
        (pending,) = b.call("publish", "status", c)
        assert pending["publication"]["pending"] == 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("current")
    parser.add_argument("previous")
    parser.add_argument("fault")
    args = parser.parse_args()
    if not __debug__:
        parser.error("verification requires Python assertions")
    private_stall(args.fault)
    for named in (False, True):
        revoke_during_publication(args.current, args.fault, named)
    queued(args.current, args.previous)
    for event in CUTS:
        for side in ("before-", "after-"):
            migration(args.current, args.previous, args.fault, side + event)
    print(json.dumps(dict(upgrade_cuts=list(CUTS), rollback=True, revoked_during_staging=2)))
