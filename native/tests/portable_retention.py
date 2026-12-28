"""Require fresh independent readback and prove that repeated cleanup cannot redeliver."""

import argparse
import json
import os
import sqlite3
from contextlib import closing

import test_watch_command as watches
from control_resilience import fenced, maintenance, refused
from portable_trial import deliver, enable, policy, watch_grant, write_policy
from portable_upgrade import cut

CUTS = ("copy-intent", "copy-unlink", "copy-sync", "copy-settle")


def setup(b):
    root = b.root / "receiver"
    root.mkdir(mode=0o700)
    recipe = b.watch("harbour")
    data = policy(
        b.root,
        "primary",
        [dict(id="news", directory=str(root))],
        [dict(watch_grant(b, recipe), originals="metadata")],
        retention=dict(min_age_seconds=0, max_entries=1, max_bytes=65536),
    )
    config = enable(b, data)
    key = deliver(b, config, recipe, "start", "X")
    args = ("publish", "reclaim", config, "news", "0")
    (inflight,) = b.call(*args)
    assert not inflight["eligible"] and inflight["entries"][0]["reason"] == "unconfirmed_delivery"
    b.call("publish", "run", config)
    stream = root / "portable/v1/primary/news"
    manifest = json.loads(next((stream / "complete").iterdir()).read_bytes())
    assert manifest["delivery_id"] == key
    obj = manifest["objects"][0]
    export = b.root / "out/.ghimera-metadata" / (obj["sha256"] + ".jsonl.gz")
    return data, args, stream, export, b.root / "out" / obj["name"], stream / obj["key"]


def check_budget(b, data, args, stream, export):
    # Each check includes the owner, manifest and every transferred object.
    cost = 2 * sum(p.stat().st_size for p in stream.rglob("*") if p.is_file())
    for limit in (cost - 1, cost):
        limits = dict(data["retention"], max_bytes=limit)
        enable(b, dict(data, retention=limits))
        (plan,) = b.call(*args)
        assert plan["eligible"] == int(limit == cost) and export.is_file()
        assert plan["readback_budget_used"] == (cost if limit == cost else 0)
        if limit < cost:
            assert plan["entries"][0]["reason"] == "readback_limit"
    enable(b, data)


def check_archive(binary, b, removed):
    with fenced(b) as root:

        def audited():
            proof = maintenance(binary, "bundle", "audit", root)
            checked = proof["publication"]
            assert checked["checked_local"] == checked["deliveries"] == checked["verified"] == 1
            assert checked["removed"] == int(removed) and checked["projections"] == 1
            return proof

        before = audited()
        earlier = b.root / "prior-report"
        earlier.write_text(json.dumps(before))
        added = root / "authority/record"
        added.write_bytes(os.urandom(16517))
        after = maintenance(binary, "bundle", "audit", root, earlier)
        stores = after["store_usage"]
        assert sum(store["logical_bytes"] for store in stores.values()) == after["bytes"]
        assert (
            sum(store["allocated_bytes"] for store in stores.values()) == after["allocated_bytes"]
        )
        assert sum(store["files"] for store in stores.values()) == after["files"]
        change = stores["authority"]
        medium = after["volumes"][change["volume"]]
        assert "authority" in medium["stores"]
        assert change["logical_bytes_per_second"] > 0
        if added.stat().st_blocks:
            assert medium["estimated_seconds_to_full"] > 0
            assert medium["allocated_bytes_per_second"] == change["allocated_bytes_per_second"]
        added.unlink()
        database = root / "state/watch-state.sqlite3"
        with sqlite3.connect(database) as db:
            saved = db.execute("SELECT digest FROM publication_manifest").fetchone()[0]
            db.execute("UPDATE publication_manifest SET digest = ?", ("0" * 64,))
        db.close()
        refused(binary, "audit", root)
        with sqlite3.connect(database) as db:
            db.execute("UPDATE publication_manifest SET digest = ?", (saved,))
        db.close()
        if not removed:
            (projection,) = (root / "out/.ghimera-metadata").iterdir()
            raw = projection.read_bytes()
            projection.write_bytes(b"x" * len(raw))
            refused(binary, "audit", root)
            projection.write_bytes(raw)
        snapshot = b.root / ("saved-after" if removed else "saved-before")
        result = maintenance(binary, "bundle", "backup", root, snapshot, "--apply")
        assert result["sha256"] == audited()["sha256"]
        proof = maintenance(binary, "bundle", "verify", snapshot, result["sha256"])
        assert proof["checked_research_archives"] == 0


def trial(binary, injected=None, point=None):
    watches.BINARY = binary
    with watches.bench() as b:
        data, args, stream, export, original, remote = setup(b)
        source = original.read_bytes()
        copy = remote.read_bytes()
        assert export.read_bytes() == copy
        (plan,) = b.call(*args)
        assert plan["eligible"] == 1 and plan["bytes"] == len(copy) and not plan["applied"], plan
        apply = (*args, "--apply", plan["review_sha256"])
        if point:
            cut(injected, point, *apply)
        else:
            check_budget(b, data, args, stream, export)
            check_archive(binary, b, False)
            for file in (remote, original, export):
                saved = file.read_bytes()
                file.write_bytes(b"x" * len(saved))
                (bad,) = b.call(*args)
                assert not bad["eligible"]
                b.call(*apply, code=1)
                assert export.exists()
                file.write_bytes(saved)
            alias = export.with_name("another-copy")
            os.link(export, alias)
            (held,) = b.call(*args)
            assert held["entries"][0]["reason"] == "shared_copy"
            alias.unlink()
            changed = dict(data)
            del changed["retention"]
            write_policy(args[2], changed)
            (no,) = b.call(*apply, code=1)
            assert no["reason"] == "retention_disabled" and export.exists()
            write_policy(args[2], data)
        (review,) = b.call(*args)
        if review["eligible"]:
            (applied,) = b.call(*args, "--apply", review["review_sha256"])
            assert applied["applied"] and applied["eligible"] == 1
        (again,) = b.call(*args)
        assert again["entries"][0]["reason"] == "already_removed" and not again["eligible"]
        assert (
            not export.exists() and original.read_bytes() == source and remote.read_bytes() == copy
        )
        if not point:
            check_archive(binary, b, True)
        (drain,) = b.call("publish", "run", args[2])
        assert not drain["verified"] and not drain["unresolved"]
        b.call("publish", "reconcile", args[2], plan["entries"][0]["delivery_id"])
        (proof,) = b.call("publish", "verify", stream)
        assert proof["deliveries"] == proof["records"] == 1
        print(
            json.dumps(dict(reclaimed=point, bytes=len(copy), blocks=plan["allocated_bytes"])),
            flush=True,
        )


def grouped(binary, injected=None, point=None):
    watches.BINARY = binary
    with watches.bench() as b:
        data, args, stream, _, _, _ = setup(b)
        data["retention"]["max_entries"] = 3
        config = enable(b, data)
        recipe = b.root / "specs/harbour.toml"
        for letter in ("Y", "Z"):
            deliver(b, config, recipe, "follow-" + letter.lower(), letter)
        b.call("publish", "run", config)
        folder = b.root / "out/.ghimera-metadata"
        database = b.root / "state/watch-state.sqlite3"
        originals = sorted(b.root.glob("out/**/*.items.jsonl.gz"))
        assert len(originals) == 3 and len(list(folder.iterdir())) == 3

        def statuses():
            with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True)) as db:
                return [state for (state,) in db.execute("SELECT status FROM publication_copy")]

        (plan,) = b.call(*args)
        assert plan["eligible"] == 3 and statuses() == ["resident"] * 3
        if point:
            cut(injected, point, *args, "--apply", plan["review_sha256"])
            expected = {"before-copy-intent": "resident", "after-copy-settle": "removed"}
            assert statuses() == [expected.get(point, "removing")] * 3
            if point == "after-copy-unlink":
                assert len(list(folder.iterdir())) == 2
            if point.endswith("copy-sync"):
                assert not list(folder.iterdir())
        (plan,) = b.call(*args)
        if plan["eligible"]:
            assert plan["eligible"] == 3
            b.call(*args, "--apply", plan["review_sha256"])
        assert statuses() == ["removed"] * 3 and not list(folder.iterdir())
        assert all(path.is_file() for path in originals)
        (again,) = b.call(*args)
        assert not again["eligible"]
        (queue,) = b.call("publish", "run", config)
        assert not queue["verified"] and not queue["unresolved"]
        (result,) = b.call("publish", "verify", stream)
        assert result["deliveries"] == result["records"] == 3
        with fenced(b) as root:
            proof = maintenance(binary, "bundle", "audit", root)["publication"]
            assert proof["checked_local"] == proof["removed"] == proof["verified"] == 3
        print(json.dumps(dict(grouped=point, copies=proof["removed"])), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("injected", nargs="?")
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    trial(args.binary)
    grouped(args.binary)
    if args.injected:
        for cutpoint in CUTS:
            for side in ("before-", "after-"):
                trial(args.binary, args.injected, side + cutpoint)
                grouped(args.binary, args.injected, side + cutpoint)
