"""Kill retained evidence conversion at durable boundaries and audit both layouts."""

import argparse
import json
import sys
from pathlib import Path

from control_resilience import fenced, maintenance, refused
from portable_upgrade import cut
from test_service_command import research_fixture

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from benchmark_audit import populate  # noqa: E402

EVENTS = ("repack-write", "repack-sync", "repack-member", "repack-seal", "repack-publish")


def trial(binary, injected, previous):
    with research_fixture(binary, research_jobs=1) as (f, _, _):
        f.free("one")
        populate(f, 2, 2, [], [])
        with fenced(f) as root:
            source = maintenance(binary, "bundle", "audit", root)
            assert source["checked_research_archives"] == 2
            for event in EVENTS:
                for edge in ("before-", "after-"):
                    point = edge + event
                    dest = f.root / point
                    args = ("bundle", "repack", root, dest, "gzip")
                    plan = maintenance(binary, *args)
                    assert plan["review"]["eligible_files"] > 0 and not dest.exists()
                    apply = (*args, plan["review_digest"], "--apply")
                    cut(injected, point, "maintenance", *apply)
                    published = point == "after-repack-publish"
                    assert dest.exists() == published
                    if published:
                        record = next(dest.glob("runs/*/ledger.jsonl.gz"))
                        saved = record.read_bytes()
                        record.write_bytes(saved[:-1])
                        refused(binary, *apply[1:])
                        record.write_bytes(saved)
                    result = maintenance(binary, *apply)
                    assert result["reconciled"] == published
                    if point == "after-repack-member":
                        assert result["reused_verified_files"] >= 1
                    assert (
                        maintenance(binary, "bundle", "audit", dest)["sha256"]
                        == result["converted_sha256"]
                    )
                    assert result["sha256"] == source["sha256"]
                    refused(binary, *apply[1:])
                    print(json.dumps(dict(point=point, verified=True)), flush=True)
            undo = ("bundle", "repack", dest, f.root / "reversed", "plain")
            token = maintenance(binary, *undo)["review_digest"]
            changed = dest / "authority/decisions.toml"
            data = changed.read_bytes()
            changed.write_bytes(data + b"\n")
            refused(binary, *undo[1:], token, "--apply")
            assert not undo[3].exists()
            changed.write_bytes(data)
            restored = maintenance(binary, *undo, token, "--apply")
            assert restored["converted_sha256"] == source["sha256"]
            old = maintenance(previous, "bundle", "audit", undo[3])
            assert old["checked_research_archives"] == source["checked_research_archives"]
            assert old["sha256"] == source["sha256"]
            assert not list(f.root.glob(".ghimera-repack-*"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for role in ("binary", "injected", "previous"):
        parser.add_argument(role)
    if not __debug__:
        raise SystemExit("enable assertions")
    trial(**vars(parser.parse_args()))
