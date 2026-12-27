"""Drive fixed-rate missions, scheduled edits and research in one Linux installation."""

import argparse
import json
import os
import tempfile
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from benchmark_arrivals import (
    PLAN,
    SOURCES,
    check_page,
    drive,
    published_pages,
    replay,
    site_urls,
    verify,
)
from control_delegation import read_items
from control_resilience import fenced, maintenance
from endurance import check_research
from profile_target import SCOPE, group_stats, start_group
from sustained import install, start_watch
from sustained_report import LIMITS, ROOT, digest
from test_service_command import research_fixture, wait_until

SPEC = json.loads((ROOT / "native/tests/fixtures/resilience-contention.json").read_bytes())
WATCH = SPEC["watch"]


def idle_watch(f, watch, *, ready=False):
    route = "/v1/collections/" + watch

    def idle():
        state = f.http("GET", route)
        if "active_run" in state or not state["run_count"]:
            return None
        if ready and state["next_run_at"] - time.time() < 10:
            return None
        return state

    return wait_until(idle, bool, timeout=SPEC["period_seconds"])


def observe(f, watch, edition):
    route = "/v1/collections/" + watch
    before = idle_watch(f, watch)
    due = before["next_run_at"]
    if due - time.time() < 5:
        raise RuntimeError("insufficient time for a scheduled edit")
    title = f"Shared edition {edition}"
    path = f.root / f"bodies/{SPEC['shared_recipe']}-plain"
    stage = path.with_suffix(".new")
    stage.write_text(f"<article><h1>{title}</h1><p>Evidence {edition}.</p></article>")
    stage.replace(path)
    started = time.monotonic()
    changed = time.time()
    run = f.http("POST", "/runs", dict(intent="What happened?", languages=["en"]), status=202)
    rid = run["run_id"]
    wait_until(
        lambda: f.http("GET", "/runs/" + rid),
        lambda job: job["phase"] in ("completed", "failed", "held"),
        timeout=WATCH["maximum_research_drain_seconds"],
    )
    check_research(f, rid)
    retired = f.http("POST", "/v1/operations/research/retire", dict(run_id=rid, apply=True))
    assert retired["applied"]
    drain = time.monotonic() - started
    assert drain <= WATCH["maximum_research_drain_seconds"]
    done = wait_until(
        lambda: f.http("GET", route),
        lambda job: job["run_count"] > before["run_count"] and "active_run" not in job,
        timeout=SPEC["period_seconds"] * WATCH["max_scheduled_periods"],
    )
    polls = done["run_count"] - before["run_count"]
    status = f.http("GET", route + f"/runs/{done['run_count']:016d}")
    assert status["state"] == "completed" and status["receipt"]["feed"]["written"] == 1
    assert 1 <= polls <= LIMITS["max_watch_polls"]
    detected = status["finished_at"] - changed
    assert 0 <= detected <= SPEC["period_seconds"] * WATCH["max_scheduled_periods"]
    return dict(
        edition=edition,
        polls=polls,
        delay_ms=1000 * detected,
        due_lag_ms=1000 * (status["finished_at"] - due),
        research_ms=1000 * drain,
    )


def period_counts(plan, keys):
    """Count verified deliveries by scheduled offer time, including the last minute."""
    windows = [Counter() for _ in range(plan["seconds"] // SPEC["period_seconds"])]
    for config, number, _job in keys:
        windows[number // (SPEC["period_seconds"] * SPEC["offered_per_second"])][config["id"]] += 1
    assert all(set(counts) == set(PLAN["synthetic_sites"]) for counts in windows)
    return windows


def trial(binary, plan):
    with research_fixture(str(binary), research_jobs=SPEC["research_slots"]) as (f, server, _):
        settings = install(f)
        keys, observations = [], []
        with f.running("--parallel-standing") as proc, ThreadPoolExecutor(max_workers=2) as pool:
            watch = start_watch(f)
            idle_watch(f, watch, ready=True)
            # Start the clock before the driver. An edit must settle before
            # the offered window closes, even if the final drain is slow.
            started = time.monotonic()
            pending = pool.submit(
                drive,
                f,
                proc,
                pool,
                plan["seconds"],
                SPEC["offered_per_second"],
                sample_seconds=SPEC["period_seconds"],
                keys=keys,
            )
            wait_until(lambda: pending.done() or len(keys) > 0, bool)
            if pending.done():
                pending.result()
                raise RuntimeError("no bounded job admitted before the first edit")
            for edition in range(1, plan["edits"] + 1):
                result = observe(f, watch, edition)
                result["settled_ms"] = 1000 * (time.monotonic() - started)
                observations.append(result)
                if pending.done() or result["settled_ms"] >= 1000 * plan["seconds"]:
                    pending.result()
                    raise RuntimeError("scheduled edit completed outside offered load")
            f.act({"id": watch}, "pause", key="done")
            committed, metrics = pending.result()
        assert len(keys) == len(committed) and metrics["offered"] == plan["offers"]
        assert set(metrics["site_counts"]) == set(PLAN["synthetic_sites"])
        metrics["period_counts"] = period_counts(plan, keys)
        metrics["replay"] = replay(f, keys, "--parallel-standing")
        proof = verify(binary, f.root / "state", committed, edits=plan["edits"])
        rows = read_items(f.root / "out")
        assert len(rows) == WATCH["initial_items"] + plan["edits"]
        pages = published_pages(plan["edits"])
        observed = Counter()
        for row in rows:
            edition = check_page(pages, row)
            observed[row["url"], row["version"]] += 1
            expected = WATCH["first_changed_version"] + edition - 1 if edition else 1
            assert row["version"] == expected
        expected_items = Counter((url, 1) for url in site_urls(SPEC["shared_recipe"]))
        changed = SOURCES["changed"]
        for i in range(plan["edits"]):
            version = WATCH["first_changed_version"] + i
            expected_items[changed["url"], version] = changed["required_per_edit"]["standing"]
        assert observed == expected_items
        server.shutdown()
        with fenced(f) as root:
            checked = maintenance(binary, "bundle", "audit", root)
        assert checked["checked_research_archives"] == plan["research"]
        assert checked["checked_raw_links"] == proof["records"]
        assert checked["pending_deliveries"] == SPEC["max_pending_after_drain"]
        return dict(
            binary_sha256=digest(binary),
            settings=settings,
            observations=observations,
            standing=len(rows),
            studies=checked["checked_research_archives"],
            raw_links=checked["checked_raw_links"],
            pending_deliveries=checked["pending_deliveries"],
            **metrics,
            **proof,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--extended", action="store_true")
    parser.add_argument("--constrained", action="store_true")
    options = parser.parse_args()
    plan = SPEC["extended" if options.extended else "short"]
    space = os.statvfs(tempfile.gettempdir())
    if not __debug__ or (space.f_files and space.f_favail < plan["offers"] * 16):
        parser.error("enable assertions and select a private volume with sufficient inodes")
    if space.f_bavail * space.f_frsize < plan["offers"] * 131072:
        parser.error("provide a dedicated test volume with 128 KiB available per offer")
    if options.constrained:
        group = json.loads(SCOPE.read_bytes())
        initial = start_group(group)
    result = trial(options.binary.resolve(), plan)
    if options.constrained:
        result["cgroup"] = dict(initial, final=group_stats(group))
    print(json.dumps(result))
