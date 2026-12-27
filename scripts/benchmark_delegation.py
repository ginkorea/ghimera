"""Compare finite, two-page collection under a concurrently changing synthetic watch."""

import argparse
import json
import math
import sqlite3
import statistics
import time
from pathlib import Path

from benchmark_service import usage, write_calls
from control_delegation import alternate, approve, read_items, research_fixture, setup
from control_fixtures import request, wait_until


def distribution(values):
    return {
        "median_ms": round(statistics.median(values), 3),
        "p95_ms": round(sorted(values)[math.ceil(0.95 * len(values)) - 1], 3),
    }


def upgrade(baseline, current):
    """Run one pre-delegation watch on the same state across both binary transitions."""
    with research_fixture(baseline) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        _, catalog["sites"]["port"] = alternate(f, catalog.pop("delegations")["notices"])
        file.write_text(json.dumps(catalog))
        watch = None
        for index, binary in enumerate((baseline, current, baseline), start=1):
            f.binary = binary
            with f.running(*options):
                if watch:
                    f.act(watch, "run_now", key=f"upgrade-{index}")
                else:
                    revision = request(f.sock, "profiles/monitor")["revision"]
                    watch = request(
                        f.sock,
                        "profiles/monitor/start",
                        dict(revision=revision, idempotency_key="watch", run_now=True),
                        202,
                    )
                status = wait_until(
                    lambda watch=watch: request(f.sock, "collections/" + watch["id"]),
                    lambda w: "active_run" not in w,
                )
                assert status["run_count"] == index
                assert sorted(r["title"] for r in read_items(f.root / "out")) == ["north", "south"]
                with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
                    (value,) = db.execute(
                        "SELECT value FROM native_control WHERE kind='api_quota_units'"
                    ).fetchone()
                    assert int(value) == index * 2
            print(f"watch state and quota verified on pass {index} with {binary}", flush=True)


def measure(binary, count, delegated):
    with research_fixture(binary, research_jobs=count) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        rule = catalog["delegations"]["notices"]
        rule.update(max_requests=2, max_units=2)
        _, site = alternate(f, rule)
        site["seeds"][0]["api"]["daily_units"] = 4 * count + 2
        catalog["sites"]["port"] = site
        if not delegated:
            del catalog["delegations"]
        file.write_text(json.dumps(catalog))
        last = (f.root / "index.jsonl").read_text().splitlines()[-1]
        page = f.root / "bodies" / json.loads(last)["body"]
        response = json.loads(page.read_text())
        start = time.perf_counter()
        with f.running(*options) as proc:
            startup = time.perf_counter() - start
            if delegated:
                approve(f, file, catalog)
            profiles = request(f.sock, "profiles")["profiles"]

            def launch(name, key, **params):
                return request(
                    f.sock,
                    "profiles/" + name + "/start",
                    dict(revision=profiles[name]["revision"], idempotency_key=key, **params),
                    202,
                )

            cpu, _, writes = usage(proc.pid)
            calls, chars = write_calls(proc.pid)
            watch = None
            latencies, lag, studies, collections = [], [], [], []
            submitted = {}
            started = time.perf_counter()
            for index in range(count):
                response["items"]["posts"][0]["name"] = f"Edition {index}"
                page.write_text(json.dumps(response))
                key = f"wave-{index}"
                sent = time.perf_counter()
                if delegated:
                    job = launch("study", key, delegation={"binding": "notices"})
                    studies.append(job["run_id"])
                    submitted[job["run_id"]] = sent
                else:
                    job = launch("collect", key)
                collections.append(job["collection_id" if delegated else "id"])
                changed = time.perf_counter()
                if watch:
                    f.act(watch, "run_now", key=key)
                else:
                    watch = launch("monitor", "watch", run_now=True)
                collected = detected = False
                while not (collected and detected):
                    if not collected:
                        if delegated:
                            status = request(f.sock, "delegations/" + job["run_id"])
                            assert status["phase"] in ("collecting", "accepted"), status
                            collected = status["phase"] == "accepted"
                            if collected:
                                assert len(status["return"]["records"]) == 2
                        else:
                            status = request(f.sock, "collections/" + job["id"])
                            collected = status["state"] == "completed"
                        if collected:
                            latencies.append(1000 * (time.perf_counter() - sent))
                    if not detected:
                        state = request(f.sock, "collections/" + watch["id"])
                        detected = "active_run" not in state
                        if detected:
                            lag.append(1000 * (time.perf_counter() - changed))
                            assert state["run_count"] == index + 1
                    if time.perf_counter() - sent > 60:
                        raise TimeoutError("watch or acquisition stalled")
                    time.sleep(0.003)
            elapsed = time.perf_counter() - started
            final_cpu, rss, final_writes = usage(proc.pid)
            last_calls, last_chars = write_calls(proc.pid)
            queue = f.http("GET", "/health")["research"]["states"]["queued"]
            drain_started = time.perf_counter()
            if delegated:
                refusal = request(
                    f.sock,
                    "profiles/study/start",
                    dict(
                        revision=profiles["study"]["revision"],
                        idempotency_key="overflow",
                        delegation=dict(binding="notices"),
                    ),
                    409,
                )
                assert "research_capacity" in str(refusal), refusal
            with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
                (spent,) = db.execute(
                    "SELECT value FROM native_control WHERE kind='api_quota_units'"
                ).fetchone()
                assert int(spent) == 4 * count
            for wave, cid in enumerate(collections):
                folder = f.root / "state/missions" / cid
                assert sorted(r["title"] for r in read_items(folder)) == [
                    f"Edition {wave}",
                    "north",
                ]
            titles = sorted(r["title"] for r in read_items(f.root / "out"))
            assert titles == sorted(["north", *(f"Edition {i}" for i in range(count))]), titles
            state_bytes = sum(
                p.stat().st_size for p in (f.root / "state").rglob("*") if p.is_file()
            )
            waits = []
            waiting = set(studies)
            while waiting:
                for run in list(waiting):
                    if f.http("GET", "/runs/" + run)["phase"] != "queued":
                        waits.append(time.perf_counter() - submitted[run])
                        waiting.remove(run)
                if time.perf_counter() - drain_started > 240:
                    raise TimeoutError("research queue stalled")
                if waiting:
                    time.sleep(0.25)
            for run in studies:
                job = wait_until(
                    lambda run=run: f.http("GET", "/runs/" + run),
                    lambda job: job["phase"] in ("completed", "held", "failed"),
                    timeout=120,
                )
                assert job["phase"] == "completed", job
            return {
                "binary": binary,
                "route": "delegated" if delegated else "bounded",
                "startup_ms": round(1000 * startup, 3),
                "waves": count,
                "research_queued_after_burst": queue,
                "max_wait_from_submit_seconds": round(max(waits, default=0), 3),
                "drain_seconds": round(time.perf_counter() - drain_started, 3) if delegated else 0,
                "provider_units": int(spent),
                "records_per_second": round(2 * count / elapsed, 2),
                "collector_cpu_seconds": round(final_cpu - cpu, 3),
                "peak_kib": rss,
                "write_bytes": final_writes - writes,
                "write_chars": last_chars - chars,
                "write_syscalls": last_calls - calls,
                "state_bytes": state_bytes,
                "watch_versions": len(titles),
                "acquisition": distribution(latencies),
                "watch": distribution(lag),
            }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("current", type=Path)
    parser.add_argument("--count", type=int, default=20)
    parser.add_argument(
        "--upgrade", action="store_true", help="check watch upgrade and rollback instead of timing"
    )
    args = parser.parse_args()
    if args.upgrade:
        upgrade(str(args.baseline.resolve()), str(args.current.resolve()))
        raise SystemExit
    for build, delegated in [(args.baseline, False), (args.current, False), (args.current, True)]:
        print(json.dumps(measure(str(build.resolve()), args.count, delegated)), flush=True)
