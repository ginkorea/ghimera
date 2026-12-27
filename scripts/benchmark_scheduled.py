"""Run a scheduled watch, both automatic missions and blocked backfills in one service."""

import argparse
import json
import os
import time
from collections import Counter
from pathlib import Path

from benchmark_service import distribution, usage

from artifact_samples import packed, sha  # isort: skip
from control_artifacts import idle, launch, publish, site
from control_delegation import read_items, research_fixture
from control_fixtures import request, wait_until
from control_resilience import fenced, maintenance
from control_turnover import HERE, approve, configure, release, verify_change

SPEC = json.loads((HERE / "fixtures/resilience-scheduled.json").read_bytes())
INVENTORY = json.loads((HERE / "fixtures" / SPEC["inventory"]).read_bytes())


def install(f, server, base, plan):
    catalog, file, options, page = configure(f, server, base)
    profiles = catalog["profiles"]
    profiles["monitor"]["schedule"] = "* * * * *"
    for rule in catalog["triggers"].values():
        assert rule["max_active"] == SPEC["trigger"]["max_active"]
        rule["max_launches"] = plan["studies"]
    rows = plan["rows"]
    name = "ports.jsonl.gz"
    source = packed(
        b"".join(
            json.dumps({"id": str(i), "value": f"Port {i}"}).encode() + b"\n" for i in range(rows)
        )
    )
    assert any(i["rows"] == rows and i["sha256"] == sha(source) for i in INVENTORY["imports"])
    path = publish(f, name, source)
    # Replay blocks on this FIFO until the independent watch finishes.
    path.unlink()
    os.mkfifo(path, 0o600)
    for n in range(plan["windows"]):
        window = f"backfill-{n}"
        count = plan["rows_per_window"]
        start = plan["first_line"] + n * count
        definition = site(
            name,
            "jsonl",
            max_objects=count,
            source_sha256=sha(source),
            first_line=start,
            last_line=start + count - 1,
        )
        definition.update(max_items_per_run=count)
        catalog["sites"][window] = definition
        profiles[window] = dict(profiles["collect"], sites=[window], overrides={})
    file.write_text(json.dumps(catalog))
    with (f.root / "service.settings").open("a") as settings:
        settings.write(f"""
[jobs]
max_jobs = {SPEC["retention"]["missions"]}
max_active_jobs = {SPEC["retention"]["missions"]}
max_queued = {SPEC["queued"]}
""")
    return catalog, file, (*options, "--parallel-standing"), page, path, source


def wait_for_reader(path):
    def connect():
        try:
            return os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        except OSError:
            return None

    fd = wait_until(connect, lambda value: value is not None)
    os.set_blocking(fd, True)
    return os.fdopen(fd, "wb")


def observe(f, watch, publisher, page, edition, path, source, window):
    route = "collections/" + watch["id"]
    before = idle(f, watch)
    if before["next_run_at"] - time.time() >= 2 * SPEC["watch"]["period_seconds"]:
        raise RuntimeError("watch is not on the expected schedule")
    limit = time.monotonic() + 2 * SPEC["watch"]["period_seconds"]
    while before["next_run_at"] - time.time() < 8:
        if time.monotonic() > limit:
            raise TimeoutError("watch stopped advancing")
        time.sleep(1)
        before = idle(f, watch)
    marker = f"Update {edition}."
    publisher.page = f"<article><h1>Harbour</h1><p>The port is open. {marker}</p></article>"
    changed = time.time()
    page.write_text(publisher.page)
    due = before["next_run_at"]
    time.sleep(max(0, due - time.time() - 4))

    def delivered():
        status = wait_until(
            lambda: request(f.sock, route),
            lambda r: r["run_count"] > before["run_count"] and "active_run" not in r,
            timeout=185,
        )
        polls = status["run_count"] - before["run_count"]
        assert polls <= SPEC["watch"]["max_polls"]
        latest = request(f.sock, f"{route}/runs/{status['run_count']:016d}")
        assert latest["state"] == "completed" and latest["receipt"]["feed"]["written"] == 1
        return dict(
            polls=polls,
            lag_ms=1000 * (latest["finished_at"] - due),
            detection_ms=1000 * (latest["finished_at"] - changed),
        )

    if window is None:
        stats = delivered()
    else:
        profile = f"backfill-{window}"
        job = launch(f, profile, profile)
        with wait_for_reader(path) as pipe:
            assert time.time() < due
            stats = delivered()
            assert request(f.sock, "collections/" + job["id"])["state"] == "running"
            pipe.write(source)
        f.reach(job, "completed")
        assert launch(f, profile, profile)["id"] == job["id"]
        assert f.act(job, "forget")["state"] == "forgotten"
    return marker, stats


def events(f):
    """Exercise the operator's paged API, including prior releases and refusals."""
    after = ""
    while True:
        data = request(f.sock, "events" + ("?after=" + after if after else ""))
        yield from data["items"]
        if "next" not in data:
            break
        assert data["next"] > after
        after = data["next"]


def ledger(f, plan, jobs, catalog):
    rules = request(f.sock, "triggers")
    assert rules.keys() == catalog["triggers"].keys()
    assert all(rule["launches"] == plan["studies"] for rule in rules.values())
    saved = list(events(f))
    assert len(saved) == len({record["id"] for record in saved})
    assert all(not event.get("duplicates_refused", 0) for event in saved)
    assert Counter(event["state"] for event in saved) == {"launched": len(jobs), "refused": 2}
    assert {event["job_id"] for event in saved if "job_id" in event} == jobs
    assert len({event["observation"] for event in saved}) == plan["studies"] + 1
    return len(saved)


def check_jobs(f, plan, edition, marker, catalog, jobs):
    before = time.monotonic()
    changes = wait_until(
        lambda: [event for event in events(f) if event["version"] == edition + 1],
        lambda rows: len(rows) == 2 and all(r["state"] != "pending" for r in rows),
    )
    page_ms = 1000 * (time.monotonic() - before)
    refusal = SPEC["trigger"]["last_refusal"] if edition > plan["studies"] else ""
    study = verify_change(f, catalog, changes, edition + 1, marker, jobs, refusal)
    ops = release(f, study)
    assert ops["research"]["retired"] == min(edition, plan["studies"])
    assert ops["scheduler"]["active"] <= SPEC["active"]
    assert ops["metrics"]["runs"]["queued"] <= SPEC["queued"]
    return dict(
        events_ms=page_ms,
        settlement_ms=1000 * (time.monotonic() - before),
        queued=ops["metrics"]["runs"]["queued"],
    )


def audit(f, binary, plan, edits, source):
    items = read_items(f.root / "state/missions")
    archived = [row for row in items if "artifact" in row["provider_record"]]
    assert (
        len(archived) == plan["rows"] and len(items) - len(archived) == plan["triggered_deliveries"]
    )
    assert (
        len(list((f.root / "state/missions").iterdir()))
        == plan["triggered_deliveries"] + plan["manual_backfills"]
    )
    digest = sha(source)
    for key, row in enumerate(
        sorted(archived, key=lambda r: r["provider_record"]["artifact"]["row"])
    ):
        meta = row["provider_record"]["artifact"]
        assert meta["row"] == key + 1 and meta["key"] == str(key) and row["version"] == 1
        assert json.loads(row["text"]) == {"id": str(key), "value": f"Port {key}"}
        assert row["watch"]["body_sha256"] == digest
    live = sorted(read_items(f.root / "out"), key=lambda r: r["version"])
    assert len(live) == edits + SPEC["watch"]["initial"] and live[0]["version"] == 1
    for i, row in enumerate(live[1:], 1):
        assert row["version"] == i + 1 and f"Update {i}." in row["text"]
    with fenced(f) as root:
        result = maintenance(binary, "bundle", "audit", root)
        assert result["checked_research_archives"] == plan["studies"]
        assert result["pending_events"] == result["pending_deliveries"] == 0
        assert result["checked_raw_links"] == len(items) + len(live)
    return dict(
        history=len(archived),
        missions=len(items) - len(archived),
        live=len(live),
        studies=plan["studies"],
        raw_links=result["checked_raw_links"],
        bytes=result["bytes"],
    )


def main(binary, scenario):
    plan = SPEC[scenario]
    edits = plan.get("changes", SPEC["watch"]["changes"])
    interval = plan["restart_interval"]
    started = time.monotonic()
    with research_fixture(binary, research_jobs=SPEC["retention"]["research"]) as (f, server, base):
        catalog, file, options, page, path, source = install(f, server, base, plan)
        jobs = set()
        observations = []
        for epoch, first in enumerate(range(1, edits + 1, interval)):
            with f.running(*options, kill=epoch % 2 == 0 and first + interval <= edits) as proc:
                if epoch == 0:
                    watch = approve(f, file, catalog)
                for edition in range(first, min(edits + 1, first + interval)):
                    window = epoch if epoch < plan["windows"] and first == edition else None
                    marker, stats = observe(f, watch, server, page, edition, path, source, window)
                    stats.update(check_jobs(f, plan, edition, marker, catalog, jobs))
                    cpu, rss, writes = usage(proc.pid)
                    assert rss <= INVENTORY["mixed"]["max_rss_kib"]
                    stats.update(
                        edition=edition,
                        epoch=epoch,
                        blocked=window is not None,
                        cpu=cpu,
                        peak_kib=rss,
                        write_bytes=writes,
                    )
                    observations.append(stats)
                    print(json.dumps(stats), flush=True)
                if edition == edits:
                    count = ledger(f, plan, jobs, catalog)
        assert len(jobs) == plan["studies"] + plan["triggered_deliveries"]
        assert sum(row["blocked"] for row in observations) == plan["blocked_before_release"]
        server.shutdown()
        checked = audit(f, binary, plan, edits, source)
        print(
            json.dumps(
                dict(
                    checked,
                    binary_sha256=sha(Path(binary).read_bytes()),
                    seconds=time.monotonic() - started,
                    blocked=plan["windows"],
                    events=count,
                    scenario=scenario,
                    jobs=len(jobs),
                    lag=distribution([r["lag_ms"] for r in observations]),
                )
            ),
            flush=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    scenario = parser.add_mutually_exclusive_group()
    scenario.add_argument(
        "--short", action="store_const", const="short", dest="scenario", help="3 scheduled changes"
    )
    scenario.add_argument(
        "--extended",
        action="store_const",
        const="extended",
        dest="scenario",
        help="1,081 scheduled changes, approximately 18 hours",
    )
    parser.set_defaults(scenario="expected")
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    main(str(args.binary.resolve()), args.scenario)
