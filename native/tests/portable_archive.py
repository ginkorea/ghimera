"""Qualify private archives with pinned digests, crash cuts and independent byte checks."""

import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path

from control_resilience import fenced
from portable_recovery import bundle, deny, seal, use_copy, watch, watches
from portable_trial import deliver
from portable_upgrade import cut

PLAN = json.loads((Path(__file__).parent / "fixtures/portable-archive.json").read_bytes())
EXPECTED = PLAN["expected"]
HEADER = b"ghimera.private-archive/1\n"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def source_tree(root):
    for path in sorted(root.iterdir(), key=lambda f: os.fsencode(f.name)):
        name = os.fsencode(path.name) + b"\0"
        if path.is_dir():
            yield b"D" + name
            yield from source_tree(path)
            yield b"E"
        else:
            assert path.is_file() and not path.is_symlink()
            yield b"F" + name + str(path.stat().st_size).encode() + b"\0" + path.read_bytes()


def damaged(snapshot, tree, stream):
    path = snapshot / "snapshot.gz"
    wire = path.read_bytes()
    assert digest(wire) == stream
    body = gzip.decompress(wire)
    wrong = "0" * 64
    verify = ("verify", snapshot, tree, "--archive")
    deny(*verify, wrong)
    deny("verify", snapshot, wrong, "--archive", stream)
    tests = {
        "prefix": b"bad" + wire,
        "truncated": wire[:-1],
        "tail": wire + b"!",
        "second_member": wire + gzip.compress(b""),
        "substitution": gzip.compress(body.replace(b"decisions.toml", b"Decisions.toml", 1)),
        "wrong_version": gzip.compress(HEADER.replace(b"/1", b"/3") + body[len(HEADER) :]),
    }
    for name, block in {
        "parent": b"D..\0EZ",
        "absolute": b"D/root\0EZ",
        "embedded_nul": b"Dpath\0name\0EZ",
        "duplicate": b"Da\0EDa\0EZ",
        "unsorted": b"Db\0EDa\0EZ",
        "oversized_name": b"D" + b"x" * 256 + b"\0EZ",
        "oversized_member": b"Fx\0009999999999999999999\0Z",
        "deep": b"Dx\0" * 65 + b"E" * 65 + b"Z",
        "missing_end": body[len(HEADER) : -1],
    }.items():
        tests[name] = gzip.compress(HEADER + block)
    for name, saved in tests.items():
        assert saved != wire, name
        path.write_bytes(saved)
        deny(*verify, digest(saved))
        deny(*verify, stream)
    path.write_bytes(wire)
    alternate = snapshot.parent / "other.gz"
    path.rename(alternate)
    path.symlink_to(alternate)
    deny(*verify, stream)
    path.unlink()
    alternate.rename(path)
    alternate.hardlink_to(path)
    deny(*verify, stream)
    alternate.unlink()
    extra = snapshot / "unexpected"
    extra.touch()
    deny(*verify, stream)
    extra.unlink()
    assert bundle(*verify, stream)["sha256"] == tree
    return set(tests) | {
        "wrong_archive",
        "wrong_inventory",
        "symlink",
        "alias",
        "unexpected_member",
    }


def interrupted(injected, point, target, args):
    cut(injected, point, "maintenance", "bundle", *args)
    committed = point == "after-publish"
    assert target.exists() == committed
    if committed:
        deny(*args)
    return committed


def trial(injected=None, operation="", point=""):
    with watches.bench() as bench:
        config = watch(bench)
        (first,) = bench.call("publish", "run", config)
        assert first["verified"] == 1
        deliver(bench, config, bench.watch("harbour"), "second", "Y")
        snapshot, restored = bench.root / "packed", bench.root / "new"
        cases = set()
        with fenced(bench) as source:
            # Include empty files, a nested directory and fields crossing decode blocks.
            private = source / "authority" / "synthetic"
            private.mkdir(mode=0o700)
            (private / "empty").touch()
            (private / ("x" * 240)).write_bytes(bytes(range(256)) * 825)
            create = ("archive", source, snapshot)
            preview = bundle(*create)
            tree = preview["sha256"]
            assert not preview["applied"] and not snapshot.exists()
            assert preview["publication"]["pending"] == EXPECTED["pending_before_restart"]
            assert preview["publication"]["deliveries"] == EXPECTED["batches"]
            if operation == "archive":
                interrupted(injected, point, snapshot, (*create, "--apply"))
            if not snapshot.exists():
                saved = bundle(*create, "--apply")
                assert saved["sha256"] == tree and saved["applied"]
                assert saved["archive"]["bytes"] <= preview["estimated_workspace_bytes"]
            wire = (snapshot / "snapshot.gz").read_bytes()
            assert gzip.decompress(wire) == HEADER + b"".join(source_tree(source)) + b"Z"
            stream = digest(wire)
            checked = bundle("verify", snapshot, tree, "--archive", stream)
            assert checked["files"] == preview["files"] and checked["bytes"] == preview["bytes"]
            assert checked["archive"]["sha256"] == stream
            assert checked["archive"]["bytes"] == len(wire)
            assert checked["archive"]["estimated_restore_bytes"] >= preview["bytes"]
            args = ("restore", snapshot, restored, tree, "--archive", stream)
            current = (*args, "--current", source)
            token = bundle(*current)["review_digest"]
            if not operation:
                cases = damaged(snapshot, tree, stream)
                deny(*args)
                deny(*current, "--reconciled", tree, "--apply")
                cases.add("unreviewed")
                later = source / "authority" / "revoked"
                later.touch()
                assert not bundle(*current)["current_matches"]
                deny(*current, "--reconciled", token, "--apply")
                assert not restored.exists()
                later.unlink()
                cases.add("stale_authority")
                vault = bench.root / "witness"
                proof = seal(source, vault)
                source.rename(bench.root / "removed")
                try:
                    detached = (*args, "--witness", vault, proof)
                    deny(*detached, "--reconciled", token, "--apply")
                    review = bundle(*detached)["review_digest"]
                    applied = bundle(*detached, "--reconciled", review, "--apply")
                    assert applied["witness"]["state"] == "consumed"
                    deny("restore", snapshot, bench.root / "other", *detached[3:])
                    cases.add("second_writer")
                finally:
                    (bench.root / "removed").rename(source)
                assert cases == set(PLAN["invalid"]), cases ^ set(PLAN["invalid"])
            else:
                apply = (*current, "--reconciled", token, "--apply")
                if operation == "restore":
                    interrupted(injected, point, restored, apply)
                if not restored.exists():
                    assert bundle(*apply)["applied"]
            assert bundle("audit", restored)["sha256"] == tree
        use_copy(bench, restored)
        (confirmed,) = bench.call("publish", "run", config)
        assert confirmed["verified"] == EXPECTED["new_publications"]
        (again,) = bench.call("publish", "run", config)
        assert (
            again["verified"]
            == again["publication"]["pending"]
            == EXPECTED["published_after_second_drain"]
        )
        target = bench.root / "receiver/portable/v1/primary/news"
        (receiver,) = bench.call("publish", "verify", target)
        assert receiver["deliveries"] == EXPECTED["batches"]
        assert receiver["records"] == receiver["originals"] == EXPECTED["editions"]
        return len(cases)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    if not __debug__:
        parser.error("enable assertions")
    watches.BINARY = parser.parse_args().binary
    print(json.dumps(dict(rejected=trial(), recovered=EXPECTED["editions"])))
