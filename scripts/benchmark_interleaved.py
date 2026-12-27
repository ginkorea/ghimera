"""Exercise resumed research turnover while independent imports fill a live collector."""

import argparse
import json
import os
import sqlite3
import tempfile
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path

from benchmark_audit import retire
from benchmark_handoff import (
    WATCH,
    Commands,
    close_cost,
    configure,
    configure_research,
    peer,
    records,
    verify_history,
)
from benchmark_turnover import SPEC, publish
from handoff_receiver import CONCURRENT, RULES, STREAM, read_batch
from handoff_watch import edition_page, update
from profile_sustained import monitor
from sustained_report import distribution

from control_fixtures import request, wait_until  # isort: skip
from control_resilience import fenced, maintenance
from portable_research import native_service
from test_service_command import research_fixture

PLAN = CONCURRENT["turnover"]


def acquired(f):
    with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        return db.execute("SELECT count(*) FROM requests WHERE host='live.test'").fetchone()[0]


def research(f, number, source):
    started = time.monotonic()
    key, receipt = retire(f, number, source)
    return key, (time.monotonic() - started) * 1000


def pending(f):
    return request(f.sock, "operations")["publication"]


def resumed(f):
    return wait_until(
        lambda: pending(f), lambda p: not p["pending"], timeout=PLAN["recovery_seconds"]
    )


def writable(root, enabled):
    # Revoke writes in existing batch directories as well as at the prefix.
    for directory in [root, *root.rglob("*")]:
        if directory.is_dir():
            directory.chmod(0o700 if enabled else 0o500)


def editions(f, sources, target, args, command):
    first = PLAN["first_version_per_outage"]
    blocked = {n + PLAN["pending_versions_per_outage"] for n in first}
    delay, recovered, studies, imports = [], [], {}, {}
    root = target / RULES["prefix"]
    root.mkdir()
    with (
        native_service(f, args) as service,
        peer(command, f.root / "shipping") as shipper,
        ThreadPoolExecutor(1) as pool,
    ):
        config = request(
            f.sock, "configurations", dict(id="live", mode="standing", recipe="live"), 201
        )
        for n in range(PLAN["watch_versions"]):
            if n in first:
                resumed(f)
                writable(root, False)
            assert f.http("GET", "/health")["research"]["available"] == 1
            study = pool.submit(research, f, n, sources[n % len(sources)])
            job = f.mission("history", f"history-{n}")
            before = acquired(f)
            update(f.root / "bodies" / WATCH["path"], edition_page(n)[1])
            if not n:
                watch = request(
                    f.sock,
                    "collections",
                    dict(
                        configuration_id="live",
                        revision=config["revision"],
                        idempotency_key="watch",
                        run_now=True,
                    ),
                    202,
                )
                route = "collections/" + watch["id"]
                run = watch["active_run"]
            else:
                run = f.act(watch, "run_now", key=f"watch-{n}")["id"]
            if n in blocked:
                backlog = pending(f)
                assert backlog["pressure"] and backlog["pending"] == PLAN["max_pending"], (
                    n,
                    backlog,
                )
                assert backlog["pending_bytes"] <= PLAN["max_pending_bytes"]
                assert (
                    request(f.sock, "operations/" + watch["id"])["waiting_for"]
                    == "publication_backpressure"
                )
            f.reach(job, "completed")
            archive = request(f.sock, "collections/" + job["id"] + "/runs/0000000000000001")
            assert archive["state"] == "completed" and job["id"] not in imports
            imports[job["id"]] = 1000 * (archive["finished_at"] - archive["queued_at"])
            if n in blocked:
                key, duration = study.result()
                assert acquired(f) == before and pending(f)["pending"] == PLAN["max_pending"]
                recovery = time.monotonic()
                writable(root, True)
            done = wait_until(
                lambda url=route + "/runs/" + run: request(f.sock, url),
                lambda r: "receipt" in r,
                timeout=PLAN["recovery_seconds"],
            )
            assert done["state"] == "completed" and done["receipt"]["feed"]["written"] == 1, done
            delay.append((done["finished_at"] - done["queued_at"]) * 1000)
            assert acquired(f) == before + 1
            if n in blocked:
                resumed(f)
                recovered.append((time.monotonic() - recovery) * 1000)
            else:
                key, duration = study.result()
            assert key not in studies
            studies[key] = duration
            assert acquired(f) == n + 1
            f.act(job, "forget")
            assert shipper.poll() is None
        assert len(recovered) == PLAN["refused_overflows"] == PLAN["outages"]
        assert resumed(f)["pending"] == PLAN["remaining_backlog"]
        producer = close_cost(service)
        delivery = close_cost(shipper)
    assert json.loads((f.root / "shipping").read_bytes())["verified"] == PLAN["watch_versions"]
    return dict(
        study_ms=distribution(list(studies.values())),
        import_ms=distribution(list(imports.values())),
        detection_ms=distribution(delay),
        resume_ms=distribution(recovered),
        producer=producer,
        shipper=delivery,
    ), imports


def verify(f, sources, target, jobs):
    assert len(sources) * PLAN["occurrences_per_publisher"] == PLAN["watch_versions"]
    for index, (server, base) in enumerate(sources):
        expected = [(base.split("//")[1], path) for path in SPEC["per_study"]["paths"]]
        assert server.calls == expected * PLAN["occurrences_per_publisher"]
        assert server.editions == [
            SPEC["per_study"]["original"].format(number=n)
            for n in range(index, PLAN["watch_versions"], len(sources))
        ]
    missions = f.root / "state/missions"
    assert {p.name for p in missions.iterdir()} == jobs.keys()
    count = sum(verify_history(missions / job) for job in jobs)
    assert count == PLAN["expected_records"]
    stream = target / STREAM
    (report,) = Commands(f).call("publish", "verify", stream)
    assert report["deliveries"] == PLAN["watch_versions"]
    local = Counter(records(f.root / "out"))
    remote = Counter()
    for path in sorted((stream / "complete").glob("*.json")):
        batch = read_batch(stream, path, True, RULES["standing"])
        (item,) = batch["records"]
        remote[batch["run"], item] += 1
    assert remote == local and len(local) == sum(local.values()) == PLAN["watch_versions"]
    assert sorted((i[4], i[2]) for _, i in remote) == [
        (n + 1, WATCH["title"].format(number=n)) for n in range(len(local))
    ]
    with fenced(f) as bundle:
        audit = maintenance(f.binary, "bundle", "audit", bundle)
        assert audit["database"] == "ok" and audit["checked_research_archives"] == len(jobs)
        assert audit["pending_deliveries"] == 0
    return dict(
        imported=count,
        verified=len(local),
        retired=len(jobs),
        publishers=len(sources),
        sha256=audit["sha256"],
    )


def measure(binary):
    with (
        research_fixture(binary, research_jobs=1) as (f, models, _),
        publish(f, SPEC["publishers"]) as (opts, sources),
        tempfile.TemporaryDirectory() as remote,
    ):
        target = Path(remote)
        hosts = [s.split("//")[1].split(":")[0] for _, s in sources]
        configure_research(
            f,
            dict(source_policy="configured_only", allowed_hosts=hosts, max_source_hosts=len(hosts)),
        )
        args, command = configure(f, target, True, 3, {"live": WATCH}, False, limits=PLAN)
        with monitor(f.root, interval=0.25, volume=True) as tree:
            started = time.monotonic()
            metrics, jobs = editions(f, sources, target, [*args, *opts], command)
            elapsed = time.monotonic() - started
        models.shutdown()
        counts = verify(f, sources, target, jobs)
        return dict(**counts, **metrics, seconds=elapsed, tree=tree)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    os.environ.update(GHIMERA_JOURNAL_STORAGE="gzip", GHIMERA_OUTBOX_STORAGE="gzip")
    print(json.dumps(measure(str(args.binary.resolve()))))
