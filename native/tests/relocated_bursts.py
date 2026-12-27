"""Read retired delegated returns and every matching delivery in an isolated copy."""

import json
import sqlite3
import time
from contextlib import closing
from pathlib import Path

from control_delegation import read_items, verify_returned_records
from control_resilience import fenced, maintenance
from relocated_bundle import check_command, isolated, restore_snapshot

PLAN = json.loads((Path(__file__).parent / "fixtures/resilience-burst-restore.json").read_bytes())


def verify(root, execute, admitted, approval, width):
    spec = PLAN["per_study"]
    studies = {manifest.stem for manifest in (root / "research").glob("*.retired")}
    assert len(studies) == len(admitted) and set(admitted.values()) == studies
    collections = set()
    records = 0
    for key, run in admitted.items():
        execute(*check_command(run))
        result = root / "research" / (run + ".output/result.json")
        harvest = json.loads(result.read_bytes())["harvest"]
        evidence = harvest["delegation"]
        params = evidence["request"]
        job = params["collection_id"]
        assert params["run_id"] == run and job not in collections
        collections.add(job)
        assert params["binding"] == spec["approval"] and params["approval"] == approval
        assert harvest["goal"]["delegation_sha256"] == evidence["sha256"]
        assert all(evidence["usage"][field] == spec[field] for field in ("requests", "units"))
        items = verify_returned_records(root / "state/missions" / job, evidence)
        wave = int(key.rsplit("-", 1)[-1])
        assert sorted(i["title"] for i in items) == [
            title.format(wave=wave) for title in spec["published_titles"]
        ]
        assert sorted(i["version"] for i in items) == spec["versions"]
        records += len(items)
    assert collections == {job.name for job in (root / "state/missions").iterdir()}

    live = read_items(root / "out")
    for cycle in range(len(studies) // width):
        watch = f"monitor{cycle}" if cycle else "monitor"
        versions = [(r["version"], r["title"]) for r in live if r["watch"]["watch_id"] == watch]
        expected = [(1, "north")] + [(i + 1, f"Edition {i}") for i in range(width)]
        assert sorted(versions) == sorted(expected)
    ledger = (root / "state/watch-state.sqlite3").as_uri()
    with closing(sqlite3.connect(ledger + "?mode=ro", uri=True)) as db:
        charges = db.execute("SELECT value FROM native_control WHERE kind='api_quota_units'")
        units = sum(int(row[0]) for row in charges)
    return dict(
        studies=len(studies),
        private_records=records,
        watch_versions=len(live),
        provider_units=units,
    )


def relocate_burst(f, admitted, approval, width, tracer):
    started = time.perf_counter()
    with fenced(f) as current:
        snapshot = f.root / f"snapshot-{len(admitted)}"
        backup = maintenance(f.binary, "bundle", "backup", current, snapshot, "--apply")
        with isolated(f.binary, current, snapshot, tracer=tracer) as (execute, scratch, _):
            proof = restore_snapshot(execute, backup["sha256"])
            counts = verify(scratch / "copy", execute, admitted, approval, width)
            assert (
                proof["checked_research_archives"]
                == proof["checked_archived_returns"]
                == counts["studies"]
            )
            assert proof["pending_deliveries"] == PLAN["pending_delivery_count"]
            assert (
                proof["checked_raw_links"] == counts["private_records"] + counts["watch_versions"]
            )
    return dict(
        counts=counts,
        snapshot_sha256=backup["sha256"],
        snapshot_bytes=backup["bytes"],
        raw_links=proof["checked_raw_links"],
        network_syscalls=0 if tracer else None,
        seconds=round(time.perf_counter() - started, 4),
    )
