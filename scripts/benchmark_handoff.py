"""Compare M12 plus an independent shipper and native publication at a fixed cutoff."""

import argparse
import collections
import contextlib
import itertools
import json
import os
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from benchmark_arrivals import admit, drive, requests
from benchmark_service import usage
from benchmark_writes import final_io
from handoff_receiver import LIMITS, LOAD, PLAN, RULES, STREAM, checked
from sustained import install
from sustained_report import digest, distribution

from artifact_samples import packed  # isort: skip
from control_artifacts import publish, site
from control_delegation import read_items
from control_fixtures import UnixConnection, request, wait_until
from control_resilience import fenced, maintenance
from endurance import check_research
from portable_research import native_service
from portable_trial import digest as digest_bytes
from portable_trial import enable, grant, policy
from test_service_command import recipe, research_fixture, toml

WATCH = PLAN["watch"]
HISTORY = PLAN["imports"]
RECEIVER = Path(__file__).with_name("handoff_receiver.py")


class Commands:
    def __init__(self, f):
        self.binary = f.binary
        self.root = f.root

    def call(self, *args):
        result = subprocess.run([self.binary, *args], capture_output=True, timeout=90)
        assert result.returncode == 0, (result.stdout, result.stderr)
        return [json.loads(line) for line in result.stdout.splitlines()]


def page(name, path, title):
    return f"https://{name}.test/{path}", PLAN["body"].format(title=title).encode()


def pages(number):
    name = PLAN["publishers"][number % LOAD["sources"]]
    for path in PLAN["paths"]:
        path = path.format(site=name)
        title = PLAN["edition"].format(number=number, site=name, page=path)
        yield f"{name}-{path}", page(name, path, title)


def live(edition):
    return page(WATCH["name"], WATCH["path"], WATCH["title"].format(number=edition))


def update(path, body):
    stage = path.with_suffix(".new")
    stage.write_bytes(body)
    stage.replace(path)


def configure(f, target, portable, workers):
    install(f)
    if portable:
        settings = f.root / "service.settings"
        settings.write_text(
            settings.read_text().replace("[jobs]", "[jobs]\nreserved_watch_queue=1")
        )
    app = Commands(f)
    options = [
        "--specs",
        f.root,
        "--allow-sources",
        "outlet_fetch,web_news",
        "--parallel-standing-sources",
        "--raw-store",
    ]
    with (f.root / "decisions.toml").open("a") as out:
        for name, source in [("live", "outlet_fetch"), ("history", "web_news")]:
            out.write(
                f'\n[[decision]]\nid="{name}"\nsources=["{source}"]\nhosts=["{name}.test"]\ndecision="collect"\nrobots="api_terms"\n'
            )
    for name in f.names:
        path = f.root / f"{name}.toml"
        spec = path.read_text().replace("render_html = true", "render_html = false")
        path.write_text(spec.replace("* * * * *", "0 0 29 2 *"))
    for name in ("history", "live"):
        config = recipe(name)
        if name == "history":
            count = HISTORY["records"]
            data = packed(
                b"".join(
                    json.dumps(dict(id=str(i), value=f"Port {i}")).encode() + b"\n"
                    for i in range(count)
                )
            )
            item = site("ports.jsonl.gz", HISTORY["format"], max_objects=count)
            item.update(hosts=["history.test"], max_items_per_run=count)
            item["seeds"][0]["url"] = "https://history.test/ports.jsonl.gz"
            config = config.replace("outlet_fetch", "web_news")
            publish(f, "ports.jsonl.gz", data, origin="https://history.test/")
        else:
            url, body = live(0)
            item = dict(
                hosts=["live.test"],
                seeds=[dict(kind="item", url=url)],
                extraction=dict(language="en"),
            )
            publish(f, WATCH["path"], body, "text/html", origin="https://live.test/")
        path = f.root / f"{name}.toml"
        path.write_text(
            config.split("[[sites]]")[0]
            + "sites = "
            + toml([dict(site_id=name, **item)])
            + "\n[pace]\nhourly_cap=100000\n"
        )
        app.call("check", path)
    grants = []
    approved = {}
    for mode in ("mission", "standing"):
        for name in RULES[mode]:
            (row,) = app.call("check", f.root / (name + ".toml"))
            approved[name] = row["sha256"]
            scope = dict(mode=mode, source=row["record_source"], revision=row["sha256"])
            if mode == "standing":
                scope["subject"] = row["watch_id"]
            grants.append(dict(grant(scope, RULES["destination"]), id=mode + "-" + name))
    if portable:
        dest = dict(id=RULES["destination"], directory=str(target), prefix=RULES["prefix"])
        config = enable(
            app,
            policy(
                f.root,
                RULES["producer"],
                [dest],
                grants,
                max_pending=LIMITS["max_pending"],
                max_bytes=LIMITS["max_pending_bytes"],
                poll_seconds=LIMITS["poll_seconds"],
                retry_seconds=LIMITS["retry_seconds"],
                directory_workers=workers,
            ),
        )
        options.extend(["--publication", config])
        shipper = [f.binary, "publish", "serve", config]
    else:
        (f.root / "approved.json").write_text(json.dumps(approved))
        shipper = [sys.executable, RECEIVER, "legacy", f.root, target]
    return options, shipper


def until(stamp):
    if (delay := stamp - time.monotonic()) > 0:
        time.sleep(delay)


def changes(f, start, rate, offered):
    delays = []
    for i in range(offered):
        at = start + i / rate
        until(at)
        for name, (_, body) in pages(i):
            update(f.root / "bodies" / name, body)
        delays.append(1000 * (time.monotonic() - at))
    return distribution(delays)


def study(f, start):
    until(start)
    run = f.http("POST", "/runs", dict(intent="What happened?", languages=["en"]), status=202)[
        "run_id"
    ]
    check_research(f, run)
    assert f.http("POST", "/v1/operations/research/retire", dict(run_id=run, apply=True))["applied"]
    return time.monotonic() - start


def monitor(f, start, editions, period):
    config = request(f.sock, "configurations", dict(id="live", mode="standing", recipe="live"), 201)
    latencies = []
    retries = 0
    for n in range(editions):
        due = start + n * period
        until(due)
        update(f.root / "bodies" / WATCH["path"], live(n)[1])
        if n == 0:
            job = request(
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
            uri = "collections/" + job["id"]
            run = job["active_run"]
        else:
            payload = json.dumps(dict(idempotency_key=f"edit-{n}", action="run_now"))
            while True:
                with contextlib.closing(UnixConnection(f.sock)) as conn:
                    conn.request(
                        "POST",
                        "/v1/" + uri + "/actions",
                        payload,
                        {"Content-Type": "application/json"},
                    )
                    response = conn.getresponse()
                    result = json.load(response)
                if response.status == 202:
                    run = result["id"]
                    break
                assert response.status == 409 and result["error"] == "queue_full", result
                assert time.monotonic() - due < period, (
                    "all admission attempts refused for one edition"
                )
                retries += 1
                time.sleep(0.01)
        route = uri + "/runs/" + run
        result = wait_until(
            lambda route=route: request(f.sock, route), lambda r: "receipt" in r, timeout=60
        )
        assert result["receipt"]["feed"]["written"] == 1, result
        latencies.append(1000 * (time.monotonic() - due))
    assert max(latencies) < period * 1000
    return dict(distribution(latencies), queue_retries=retries)


def resume_target(target, start):
    until(start + LOAD["outage_seconds"])
    assert not any((target / RULES["prefix"]).iterdir())
    (target / RULES["prefix"]).chmod(0o700)
    return time.monotonic() - start


@contextlib.contextmanager
def peer(command, log):
    with log.open("wb") as out:
        proc = subprocess.Popen(command, stdout=out)
    try:
        yield proc
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)


def close_cost(proc):
    assert proc.poll() is None
    cpu, peak, _ = usage(proc.pid)
    counts = final_io(proc)
    assert peak <= LIMITS["max_rss_kib"]
    return dict(counts, cpu_seconds=cpu, peak_kib=peak)


def settle_remote(f, shipper, receiver, expected, target, portable):
    deadline = time.monotonic() + LIMITS["max_drain_seconds"]
    peak = 0
    while time.monotonic() < deadline:
        assert shipper.poll() is None and receiver.poll() is None
        pending = (
            request(f.sock, "operations")["publication"]["pending"]
            if portable
            else expected - sum(1 for _ in (f.root / ".shipped").glob("*gz"))
        )
        peak = max(peak, pending)
        if not pending and len((target / "clock").read_text().splitlines()) == expected:
            return peak
        time.sleep(0.15)
    raise AssertionError(
        ("receiver did not drain", pending, expected, (f.root / "errors").read_text()[-450:])
    )


def records(path):
    from gzip import decompress

    for row in read_items(path):
        yield (
            row["watch"]["run_id"],
            checked(row, decompress((path / row["provider_record"]["raw"]["key"]).read_bytes())),
        )


def verify(f, target, clock, metrics, admitted, history, editions, period):
    local = collections.Counter()
    jobs = f.root / "state/missions"
    assert {p.name for p in jobs.iterdir()} == set(admitted) | {history["id"]}
    for job, name in admitted.items():
        rows = list(records(jobs / job))
        assert len(rows) == PLAN["expected"]["records_per_job"]
        assert {r[1][1] for r in rows} == {
            f"https://{name}.test/{p.format(site=name)}" for p in PLAN["paths"]
        }
        local.update(rows)
    local.update(records(f.root / "out"))
    assert sum(local.values()) == len(local) == len(admitted) * 2 + editions
    data = [json.loads(row["text"]) for row in read_items(jobs / history["id"])]
    assert len(data) == HISTORY["records"] and sorted(data, key=lambda row: int(row["id"])) == [
        dict(id=str(i), value=f"Port {i}") for i in range(len(data))
    ]
    arrivals = [float(row) - clock for row in (target / "clock").read_text().splitlines()]
    receipts = [json.loads(line) for line in (target / "receipts").read_bytes().splitlines()]
    assert len(arrivals) == len(receipts) == len(admitted) + editions
    assert len({r["run"] for r in receipts}) == len(receipts)
    assert local == collections.Counter(
        (entry["run"], tuple(row)) for entry in receipts for row in entry["records"]
    )
    eligible = {}
    for number in range(metrics["offered"]):
        for _, (url, body) in pages(number):
            eligible[url, digest_bytes(body)] = number / metrics["per_second"]
    assert len(eligible) == metrics["offered"] * 2
    seen = set()
    timely = collections.Counter()
    collected = collections.Counter()
    delays = collections.defaultdict(list)
    watch = [None] * editions
    backlog = []
    for t, entry in zip(arrivals, receipts, strict=True):
        assert t >= LOAD["outage_seconds"]
        for name, url, _title, sha, version in entry["records"]:
            if name == WATCH["name"]:
                number = version - 1
                assert 0 <= number < editions and watch[number] is None
                expected, body = live(number)
                assert expected == url and sha == digest_bytes(body)
                watch[number] = t
                due = number * period
            else:
                assert version == 1 and (url, sha) in eligible
                due = eligible[url, sha]
                if (url, sha) in seen:
                    continue
                seen.add((url, sha))
            if due < LOAD["outage_seconds"]:
                backlog.append(t)
            assert t >= due
            delays[name].append(1000 * (t - due))
            collected[name] += 1
            if t <= metrics["seconds"]:
                timely[name] += 1
    assert None not in watch and all(
        timely[p] >= LOAD["min_progress_each"] for p in [*PLAN["publishers"], WATCH["name"]]
    )
    watch_ontime = timely[WATCH["name"]]
    return dict(
        versions_by_cutoff=timely.total() - watch_ontime,
        watch_by_cutoff=watch_ontime,
        eligible_versions=len(eligible),
        all_verified_versions=len(seen),
        short_lived_missed=len(eligible) - len(seen),
        repeated_observations=2 * len(admitted) - len(seen),
        timely_by_source=timely,
        recovered_by_source=collected,
        history_local=len(data),
        lag_ms={k: distribution(v) for k, v in delays.items()},
        publication_lag_ms=distribution(list(itertools.chain.from_iterable(delays.values()))),
        oldest_cohort_drain_seconds=round(max(backlog) - LOAD["outage_seconds"], 3),
        last_receiver_seconds=round(max(arrivals), 3),
        verified_batches=len(arrivals),
    )


def replay(f, opts, keys, target, portable):
    before = requests(f)
    initial = {p for p in target.rglob("*") if p.is_file()}
    start = time.monotonic()
    with native_service(f, opts) as proc:
        for config, number, job in keys:
            assert admit(f.sock, config, number) == (job, None)
        assert f.http("GET", "/health")["jobs"] == 1
        if portable:
            assert request(f.sock, "operations")["publication"]["pending"] == 0
        cost = close_cost(proc)
    assert requests(f) == before and initial == {p for p in target.rglob("*") if p.is_file()}
    return dict(
        keys=len(keys),
        seconds=round(time.monotonic() - start, 3),
        new_requests=0,
        new_deliveries=0,
        cost=cost,
    )


def measure(binary, portable, seconds, rate, workers):
    period = WATCH["interval_seconds"]
    editions = (seconds + period - 1) // period
    role = "portable" if portable else "legacy"
    with research_fixture(str(binary)) as (f, server, base), tempfile.TemporaryDirectory() as dest:
        target = Path(dest)
        assert list(f.names) == PLAN["publishers"]
        opts, cmd = configure(f, target, portable, workers)
        (target / RULES["prefix"]).mkdir(mode=0o500)
        inbox = [sys.executable, RECEIVER, "receiver", target, role]
        for i in range(len(f.names)):
            for key, (_, body) in pages(i):
                update(f.root / "bodies" / key, body)
        keys = []
        with (
            native_service(f, opts) as service,
            peer(cmd, f.root / "shipping") as shipper,
            peer(inbox, target / "clock") as receiver,
            ThreadPoolExecutor(5) as tasks,
            ThreadPoolExecutor(1) as pool,
        ):
            start = time.monotonic() + 0.35
            source = tasks.submit(changes, f, start, rate, seconds * rate)
            outage = tasks.submit(resume_target, target, start)
            live_task = tasks.submit(monitor, f, start, editions, period)
            research = tasks.submit(study, f, start)
            history = f.mission("history")
            admitted, metrics = drive(
                f,
                service,
                pool,
                seconds,
                rate,
                keys=keys,
                sample_seconds=1,
                clock=start,
                retained_elsewhere=1,
            )
            watch_ms = live_task.result()
            history_status = f.reach(history, "completed")
            archive = request(f.sock, "collections/" + history["id"] + "/runs/0000000000000001")
            assert archive["state"] == history_status["state"]
            peers = dict(
                study_seconds=research.result(),
                watch_detection_ms=watch_ms,
                archive_seconds=archive["finished_at"] - archive["queued_at"],
                source_drift_ms=source.result(),
                receiver_offline_seconds=outage.result(),
            )
            pending = settle_remote(
                f, shipper, receiver, len(admitted) + editions, target, portable
            )
            cut = time.monotonic() - start
            producer = close_cost(service)
            publishing = close_cost(shipper)
            readback = close_cost(receiver)
        report = json.loads((f.root / "shipping").read_text())
        assert report["verified"] == len(admitted) + editions, report
        if portable:
            (final,) = Commands(f).call("publish", "verify", target / STREAM)
            assert final["deliveries"] == report["verified"], final
        evidence = verify(f, target, start, metrics, admitted, history, editions, period)
        repeated = replay(f, opts, keys, target, portable)
        with fenced(f) as bundle:
            audit = maintenance(f.binary, "bundle", "audit", bundle)
        assert audit["database"] == "ok" and audit["checked_research_archives"] == 1
        assert audit["pending_deliveries"] == 0
        work = {
            key: producer[key] + publishing[key]
            for key in ("cpu_seconds", "wchar", "write_bytes", "cancelled_write_bytes")
        }
        verified = evidence["all_verified_versions"] + editions
        ratios = {
            k: round(verified * 1e9 / work[k], 3) if work[k] else None
            for k in ("wchar", "write_bytes")
        }
        return dict(
            binary_sha256=digest(binary),
            role=role,
            reserved_watch_queue=int(portable),
            workers=workers if portable else 1,
            metrics=metrics,
            **peers,
            evidence=evidence,
            pending_during_drain=pending,
            shipper_result=report,
            total_seconds=cut,
            versions_per_hour=round(verified * 3600 / cut, 3),
            versions_per_gb=ratios,
            producer=producer,
            publishing=publishing,
            combined=work,
            receiver=readback,
            offline_replay=repeated,
            allocated=audit.get("allocated_bytes"),
            local_bytes=audit["bytes"],
            destination_bytes=sum(
                p.stat().st_size for p in (target / RULES["prefix"]).rglob("*") if p.is_file()
            ),
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prior", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--quick", action="store_true")
    parser.add_argument("--workers", type=int, choices=range(1, 5), default=3)
    parser.add_argument("--pairs", type=int, default=LOAD["repeats"])
    parser.add_argument("--only", choices=["portable", "legacy"])
    args = parser.parse_args()
    if not __debug__ or args.pairs < 1:
        parser.error("enable assertions and use at least one pair")
    cpus = sorted(os.sched_getaffinity(0))[: LOAD["cpus"]]
    assert len(cpus) == LOAD["cpus"]
    os.sched_setaffinity(0, cpus)
    arms = [(args.prior, False), (args.candidate, True)]
    seconds, rate = (9, 8) if args.quick else (LOAD["seconds"], LOAD["offers_per_second"])
    for pair in range(args.pairs):
        for binary, portable in arms[:: (-1 if pair % 2 else 1)]:
            if args.only and portable != (args.only == "portable"):
                continue
            result = measure(binary.resolve(), portable, seconds, rate, args.workers)
            if not args.quick:
                assert result["evidence"]["eligible_versions"] == LOAD["eligible_versions"]
            print(
                json.dumps(dict(pair=pair + 1, cpus=cpus, quick=args.quick, **result)), flush=True
            )


if __name__ == "__main__":
    main()
