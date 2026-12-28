"""Compare finite, two-page collection under a concurrently changing synthetic watch."""

import argparse
import json
import sqlite3
import time
from contextlib import closing
from pathlib import Path

from benchmark_service import distribution, usage, write_calls
from control_delegation import alternate, approve, read_items, research_fixture, setup
from control_fixtures import request, wait_until
from control_resilience import fenced, rollback_readers
from profile_sustained import monitor as sample_tree


def upgrade(baseline, current):
    """Run one pre-delegation watch on the same state across both binary transitions."""
    with research_fixture(baseline) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        _, catalog["sites"]["port"] = alternate(f, catalog.pop("delegations")["notices"])
        file.write_text(json.dumps(catalog))
        watch = None
        for index, binary in enumerate((baseline, current, baseline), start=1):
            if index == 3 and current != baseline:
                with fenced(f) as root:
                    rollback_readers(current, root, bundle=True)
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
                with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
                    (value,) = db.execute(
                        "SELECT value FROM native_control WHERE kind='api_quota_units'"
                    ).fetchone()
                    assert int(value) == index * 2
            print(f"watch state and quota verified on pass {index} with {binary}", flush=True)


def measure(binary, count, delegated, cycles=1, *, relocate=False, tracer=None):
    with research_fixture(binary, research_jobs=count) as (f, server, base):
        catalog, file, options = setup(f, server, base)
        if relocate:
            options = (*options, "--raw-store")
        if cycles > 1:
            with (f.root / "service.settings").open("a") as settings:
                settings.write(f"\n[jobs]\nmax_jobs={count}\nmax_active_jobs=1\n")
        rule = catalog["delegations"]["notices"]
        rule.update(max_requests=2, max_units=2)
        _, site = alternate(f, rule)
        site["seeds"][0]["api"]["daily_units"] = 4 * count * cycles + 2
        for i in range(1, cycles):
            catalog["profiles"][f"monitor{i}"] = catalog["profiles"]["monitor"].copy()
        catalog["sites"]["port"] = site
        if not delegated:
            del catalog["delegations"]
        file.write_text(json.dumps(catalog))
        last = (f.root / "index.jsonl").read_text().splitlines()[-1]
        page = f.root / "bodies" / json.loads(last)["body"]
        response = json.loads(page.read_text())
        old = {}
        for cycle in range(cycles):
            monitor = "monitor" if not cycle else f"monitor{cycle}"
            result = burst(
                f,
                options,
                file,
                catalog,
                page,
                response,
                count,
                delegated,
                cycle,
                monitor,
                old,
                cycles > 1,
            )
            if cycles > 1:
                with f.running(*options):
                    revision = request(f.sock, "profiles/study")["revision"]
                    for key, run in old.items():
                        previous = request(
                            f.sock,
                            "profiles/study/start",
                            dict(
                                revision=revision,
                                idempotency_key=key,
                                delegation=dict(binding="notices"),
                            ),
                            202,
                        )
                        assert (
                            previous["run_id"] == run
                            and f.http("GET", "/runs/" + run)["phase"] == "completed"
                        )
                        status = request(f.sock, "delegations/" + run)
                        assert status["collection_retired"] and status["phase"] == "accepted"
                        assert len(status["return"]["records"]) == 2
                    current = request(f.sock, "operations")
                    assert current["research"]["available"] == count
                    assert current["missions"]["jobs"] == 0
                    with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
                        assert sum(
                            int(r[0])
                            for r in db.execute(
                                "SELECT value FROM native_control WHERE kind='api_quota_units'"
                            )
                        ) == 4 * count * (cycle + 1)
                    assert len(read_items(f.root / "out")) == (count + 1) * (cycle + 1)
                    assert len(read_items(f.root / "state/missions")) == 2 * count * (cycle + 1)
                if relocate:
                    from relocated_bursts import relocate_burst

                    approval = catalog["delegations"]["notices"]["approval"]
                    result["relocated"] = relocate_burst(f, old, approval, count, tracer)
            yield result


def burst(
    f, options, file, catalog, page, response, count, delegated, cycle, monitor, old, recycle
):
    binary = f.binary
    start = time.perf_counter()
    with sample_tree(f.root, interval=0.25) as tree, f.running(*options) as proc:
        startup = time.perf_counter() - start
        if delegated and cycle == 0:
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
            key = f"wave-{cycle}-{index}"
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
                watch = launch(monitor, f"watch-{cycle}", run_now=True)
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
                    idempotency_key=f"overflow-{cycle}",
                    delegation=dict(binding="notices"),
                ),
                409,
            )
            assert "research_capacity" in str(refusal), refusal
        with closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
            spent = sum(
                int(row[0])
                for row in db.execute(
                    "SELECT value FROM native_control WHERE kind='api_quota_units'"
                )
            )
            assert int(spent) == 4 * count * (cycle + 1), spent
        for wave, cid in enumerate(collections):
            folder = f.root / "state/missions" / cid
            assert sorted(r["title"] for r in read_items(folder)) == [
                f"Edition {wave}",
                "north",
            ]
        titles = sorted(
            r["title"] for r in read_items(f.root / "out") if r["watch"]["watch_id"] == monitor
        )
        assert titles == sorted(["north", *(f"Edition {i}" for i in range(count))]), titles
        state_bytes = sum(p.stat().st_size for p in (f.root / "state").rglob("*") if p.is_file())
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
        drained = time.perf_counter() - drain_started
        if recycle:
            assert drained < 240
            f.act(watch, "pause", key=f"pause-{cycle}")
            status = request(f.sock, "operations")["research"]
            assert status["available"] == 0 and status["states"]["completed"] == count, status
            missions = request(f.sock, "operations")["missions"]
            assert missions["jobs"] == missions["capacity"] == count
            for i, run in enumerate(studies):
                route = "operations/research/retire"
                assert not request(f.sock, route, dict(run_id=run))["applied"]
                assert request(f.sock, route, dict(run_id=run, apply=True))["applied"]
                assert not request(f.sock, route, dict(run_id=run, apply=True))["applied"]
                route = "delegations/" + run
                review = dict(request_sha256=request(f.sock, route)["request_sha256"])
                assert not request(f.sock, route + "/retire", review)["applied"]
                assert request(f.sock, route + "/retire", dict(review, apply=True))["applied"]
                old[f"wave-{cycle}-{i}"] = run
            status = request(f.sock, "operations")["research"]
            assert status["available"] == count and status["retired"] == len(old)
            assert request(f.sock, "operations")["missions"]["jobs"] == 0
        total_cpu, _, total_writes = usage(proc.pid)
        _, total_chars = write_calls(proc.pid)
        return {
            "cycle": cycle + 1,
            "tree": tree,
            "through_retirement": dict(
                seconds=time.perf_counter() - started,
                cpu_seconds=total_cpu - cpu,
                write_bytes=total_writes - writes,
                write_chars=total_chars - chars,
            ),
            "mission_slots_released": len(collections) if recycle else 0,
            "research_slots_released": len(studies) if recycle else 0,
            "private_records": len(collections) * 2,
            "research_bytes": sum(
                p.stat().st_size for p in (f.root / "research").rglob("*") if p.is_file()
            ),
            "wait": distribution([1000 * w for w in waits]) if waits else None,
            "binary": binary,
            "route": "delegated" if delegated else "bounded",
            "startup_ms": round(1000 * startup, 3),
            "waves": count,
            "research_queued_after_burst": queue,
            "max_wait_from_submit_seconds": round(max(waits, default=0), 3),
            "drain_seconds": round(drained, 3) if delegated else 0,
            "provider_units": int(spent) - 4 * count * cycle,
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
    parser.add_argument("--cycles", type=int, default=1)
    parser.add_argument(
        "--relocate",
        action="store_true",
        help="restore and verify all retired jobs after each cycle",
    )
    parser.add_argument(
        "--strace", type=Path, help="require zero network syscalls on offline replay"
    )
    args = parser.parse_args()
    if args.relocate and (args.cycles <= 1 or args.upgrade):
        parser.error("use --relocate with --cycles greater than one")
    if args.strace and not args.relocate:
        parser.error("use --strace with --relocate")
    if not __debug__ or min(args.count, args.cycles) < 1:
        parser.error("enable assertions and supply positive counts")
    if args.cycles > 1:
        for result in measure(
            str(args.current.resolve()),
            args.count,
            True,
            args.cycles,
            relocate=args.relocate,
            tracer=args.strace,
        ):
            print(json.dumps(result), flush=True)
        raise SystemExit
    if args.upgrade:
        upgrade(str(args.baseline.resolve()), str(args.current.resolve()))
        raise SystemExit
    for build, delegated in [(args.baseline, False), (args.current, False), (args.current, True)]:
        print(json.dumps(next(measure(str(build.resolve()), args.count, delegated))), flush=True)
