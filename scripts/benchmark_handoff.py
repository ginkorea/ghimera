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
import tomllib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from benchmark_arrivals import PLAN as ARRIVALS
from benchmark_arrivals import admit, drive, requests
from benchmark_service import final_io, usage
from handoff_receiver import CONCURRENT, HOUR, LIMITS, LOAD, PLAN, RULES, STREAM, checked
from handoff_watch import OFFERS, OfferClock, anchor, edition_page, offset, scheduled, until, update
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
LATENCY = json.loads(
    (
        Path(__file__).resolve().parents[1] / "native/tests/fixtures/portable-latency.json"
    ).read_bytes()
)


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


def configure(f, target, portable, workers, watches, hourly, *, limits=LIMITS, wake=False):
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
        for name in ("history", *watches):
            source = "web_news" if name == "history" else "outlet_fetch"
            out.write(
                f'\n[[decision]]\nid="{name}"\nsources=["{source}"]\nhosts=["{name}.test"]\ndecision="collect"\nrobots="api_terms"\n'
            )
    for name in f.names:
        path = f.root / f"{name}.toml"
        spec = path.read_text().replace("render_html = true", "render_html = false")
        path.write_text(spec.replace("* * * * *", "0 0 29 2 *"))
    for name in ("history", *watches):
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
            url, body = edition_page(0, watches[name])
            if hourly:
                config = config.replace("0 0 29 2 *", HOUR["schedule"])
            item = dict(
                hosts=[name + ".test"],
                seeds=[dict(kind="item", url=url)],
                extraction=dict(language="en"),
            )
            publish(f, watches[name]["path"], body, "text/html", origin=f"https://{name}.test/")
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
        for name in watches if mode == "standing" else RULES[mode]:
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
                max_pending=limits["max_pending"],
                max_bytes=limits["max_pending_bytes"],
                poll_seconds=LIMITS["poll_seconds"],
                retry_seconds=LIMITS["retry_seconds"],
                directory_workers=workers,
                **({"wake_on_write": True} if wake else {}),
            ),
        )
        options.extend(["--publication", config])
        shipper = [f.binary, "publish", "serve", config]
    else:
        (f.root / "approved.json").write_text(json.dumps(approved))
        shipper = [sys.executable, RECEIVER, "legacy", f.root, target]
    return options, shipper


def changes(f, start, rate, offered, offers, delay_ms=0):
    delays = []
    for i in range(offered):
        at = start + i / rate
        until(at + delay_ms / 1000)
        for name, (_, body) in pages(i):
            update(f.root / "bodies" / name, body)
        delays.append(1000 * (offers.publish() - at))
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
        update(f.root / "bodies" / WATCH["path"], edition_page(n)[1])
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


def resume_target(target, start, outage=LOAD["outage_seconds"]):
    until(start + outage)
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


def records(path, watches=RULES["standing"]):
    from gzip import decompress

    for row in read_items(path):
        yield (
            row["watch"]["run_id"],
            checked(
                row, decompress((path / row["provider_record"]["raw"]["key"]).read_bytes()), watches
            ),
        )


def verify_history(folder):
    data = [json.loads(row["text"]) for row in read_items(folder)]
    assert len(data) == HISTORY["records"] and sorted(data, key=lambda row: int(row["id"])) == [
        dict(id=str(i), value=f"Port {i}") for i in range(len(data))
    ]
    return len(data)


def verify(
    f,
    target,
    clock,
    metrics,
    admitted,
    history,
    editions,
    period,
    watches,
    hourly,
    keys,
    offers,
    declined,
    outage,
):
    local = collections.Counter()
    jobs = f.root / "state/missions"
    eligible = {
        (url, digest_bytes(body)): number
        for number in range(metrics["offered"])
        for _, (url, body) in pages(number)
    }
    assert len(eligible) == metrics["offered"] * 2
    requested = {job: number for _, number, job in keys}
    assert set(requested) == set(admitted)
    assert set(requested.values()).isdisjoint(declined)
    assert len(requested) + len(declined) == metrics["offered"]
    observations = []
    mismatches = collections.Counter()
    first_mismatches = []
    missed = collections.Counter()
    outcomes = {}
    assert {p.name for p in jobs.iterdir()} == set(admitted) | {history["id"]}
    for job, name in admitted.items():
        rows = list(records(jobs / job))
        assert len(rows) == PLAN["expected"]["records_per_job"]
        assert {r[1][1] for r in rows} == {
            f"https://{name}.test/{p.format(site=name)}" for p in PLAN["paths"]
        }
        for _, (_, url, _, sha, _) in rows:
            expected = requested[job]
            observed = eligible[url, sha]
            observations.append((expected, observed))
            if observed != expected:
                sample = offers.turnover(expected, observed, len(PLAN["publishers"]))
                mismatches[sample["phase"]] += 1
                if len(first_mismatches) < 12:
                    first_mismatches.append(sample)
            outcomes[expected, url] = observed
        local.update(rows)
    local.update(records(f.root / "out", watches))
    assert sum(local.values()) == len(local) == len(admitted) * 2 + editions
    historical = verify_history(jobs / history["id"])
    arrivals = [float(row) - clock for row in (target / "clock").read_text().splitlines()]
    receipts = [json.loads(line) for line in (target / "receipts").read_bytes().splitlines()]
    assert len(arrivals) == len(receipts) == len(admitted) + editions
    assert len({r["run"] for r in receipts}) == len(receipts)
    assert local == collections.Counter(
        (entry["run"], tuple(row)) for entry in receipts for row in entry["records"]
    )
    seen = set()
    timely = collections.Counter()
    collected = collections.Counter()
    delays = collections.defaultdict(list)
    watch = {name: [None] * (editions // len(watches)) for name in watches}
    backlog = []
    for t, entry in zip(arrivals, receipts, strict=True):
        assert t >= outage
        for name, url, _title, sha, version in entry["records"]:
            if name in watches:
                number = version - 1
                assert 0 <= number < len(watch[name]) and watch[name][number] is None
                expected, body = edition_page(number, watches[name])
                assert expected == url and sha == digest_bytes(body)
                watch[name][number] = t
                due = offset(number, period, hourly)
            else:
                assert version == 1 and (url, sha) in eligible
                due = eligible[url, sha] / metrics["per_second"]
                if (url, sha) in seen:
                    continue
                seen.add((url, sha))
            if due < outage:
                backlog.append(t)
            assert t >= due
            delays[name].append(1000 * (t - due))
            collected[name] += 1
            if t <= metrics["seconds"]:
                timely[name] += 1
    assert all(None not in times for times in watch.values())
    assert all(timely[p] >= LOAD["min_progress_each"] for p in [*PLAN["publishers"], *watches])
    watch_ontime = sum(timely[name] for name in watches)
    for key, number in eligible.items():
        if key in seen:
            continue
        if number in declined:
            missed[declined[number]] += 1
        else:
            observed = outcomes[number, key[0]]
            assert observed != number
            if observed > number:
                missed["superseded"] += 1
            elif offers.started[number] < offers.published[number]:
                missed["read_previous_before_publication"] += 1
            else:
                missed["read_previous_after_publication"] += 1
    assert missed.total() == len(eligible) - len(seen)
    editions_read = offers.report(observations)
    assert mismatches.total() == len(observations) - editions_read["current"]
    return dict(
        offer_editions=editions_read,
        missed_reasons=missed,
        mismatched_reads=mismatches,
        mismatch_sample=first_mismatches,
        verified_after_cutoff={k: n - timely[k] for k, n in collected.items()},
        versions_by_cutoff=timely.total() - watch_ontime,
        watch_by_cutoff=watch_ontime,
        eligible_versions=len(eligible),
        all_verified_versions=len(seen),
        short_lived_missed=len(eligible) - len(seen),
        repeated_observations=2 * len(admitted) - len(seen),
        timely_by_source=timely,
        recovered_by_source=collected,
        history_local=historical,
        lag_ms={k: distribution(v) for k, v in delays.items()},
        publication_lag_ms=distribution(list(itertools.chain.from_iterable(delays.values()))),
        oldest_cohort_drain_seconds=round(max(backlog) - outage, 3),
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


def configure_research(f, policy):
    recipe_path = f.root / "research.recipe"
    recipe = tomllib.loads(recipe_path.read_text())
    recipe["research"].update(policy)
    recipe_path.write_text("".join(f"{k} = {toml(v)}\n" for k, v in recipe.items()))


def measure(
    binary,
    portable,
    seconds,
    rate,
    workers,
    hourly=False,
    scoped=False,
    *,
    wake=False,
    after_publication=False,
    delayed=False,
    ready_delay_ms=0,
):
    offers = OfferClock(after_publication)
    outage_seconds = LATENCY["outage_seconds"] if delayed else LOAD["outage_seconds"]
    receiver_ms = LATENCY["receiver_ms"] if delayed else LOAD["slow_receiver_ms"]
    delay_ms = LATENCY["publisher_delay_ms"] if delayed else 0
    declined = {}
    watches = {w["name"]: w for w in (HOUR["watches"] if hourly else [WATCH])}
    period = HOUR["period_seconds"] if hourly else WATCH["interval_seconds"]
    editions = ((seconds + period - 1) // period + int(hourly)) * len(watches)
    role = "portable" if portable else "legacy"
    with research_fixture(str(binary)) as (f, server, base), tempfile.TemporaryDirectory() as dest:
        target = Path(dest)
        assert list(f.names) == PLAN["publishers"]
        if scoped:
            configure_research(f, CONCURRENT["hour"]["research"])
        opts, cmd = configure(f, target, portable, workers, watches, hourly, wake=wake)
        (target / RULES["prefix"]).mkdir(mode=0o500)
        inbox = [
            sys.executable,
            RECEIVER,
            "receiver",
            target,
            "hour" if hourly else role,
            str(receiver_ms),
        ]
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
            start = anchor() if hourly else time.monotonic() + 0.35
            source = tasks.submit(changes, f, start, rate, seconds * rate, offers, delay_ms)
            outage = tasks.submit(resume_target, target, start, outage_seconds)
            if hourly:
                monitors = {
                    name: tasks.submit(scheduled, f, start, editions // len(watches), watch)
                    for name, watch in watches.items()
                }
            else:
                live_task = tasks.submit(monitor, f, start, editions, period)
            research = tasks.submit(study, f, start)
            if hourly:
                until(start - 0.15)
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
                on_offer=offers.offer,
                on_admission=offers.accepted,
                ready_delay_ms=ready_delay_ms,
                declined=declined,
            )
            watch_ms = (
                {k: v.result() for k, v in monitors.items()} if hourly else live_task.result()
            )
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
        evidence = verify(
            f,
            target,
            start,
            metrics,
            admitted,
            history,
            editions,
            period,
            watches,
            hourly,
            keys,
            offers,
            declined,
            outage_seconds,
        )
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
            publisher_delay_ms=delay_ms,
            receiver_ms=receiver_ms,
            ready_delay_ms=ready_delay_ms,
            wake_on_write=portable and wake,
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
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument("--quick", action="store_true")
    profiles.add_argument("--hour", choices=("pilot", "full"))
    parser.add_argument(
        "--delayed",
        action="store_true",
        help="vary source availability, receiver speed and outage in a scoped pilot",
    )
    parser.add_argument(
        "--wait-for-source",
        action="store_true",
        help="apply the measured independent publication lag to mission eligibility",
    )
    parser.add_argument(
        "--audit-requests",
        action="store_true",
        help="require exact content and access-policy request accounting in scoped pilots",
    )
    parser.add_argument(
        "--compare-native",
        action="store_true",
        help="compare two native publishers under the original overload",
    )
    parser.add_argument(
        "--after-publication",
        action="store_true",
        help="trigger missions after both pages change, charging all delay to the same tick",
    )
    parser.add_argument(
        "--scoped",
        action="store_true",
        help="restrict the hourly research recipe to an independent publisher",
    )
    parser.add_argument(
        "--additional-rate",
        type=int,
        choices=range(1, 6),
        help="supplemental scoped trial under disk contention",
    )
    parser.add_argument(
        "--wake-on-write", action="store_true", help="request early native publisher wakeups"
    )
    parser.add_argument("--workers", type=int, choices=range(1, 5), default=3)
    parser.add_argument("--pairs", type=int, default=LOAD["repeats"])
    parser.add_argument("--only", choices=["portable", "legacy"])
    args = parser.parse_args()
    if not __debug__ or args.pairs < 1:
        parser.error("enable assertions and use at least one pair")
    cpus = sorted(os.sched_getaffinity(0))[: LOAD["cpus"]]
    assert len(cpus) == LOAD["cpus"]
    os.sched_setaffinity(0, cpus)
    if args.additional_rate and not args.scoped:
        parser.error("--additional-rate requires --hour and --scoped")
    if args.scoped and not args.hour:
        parser.error("--scoped requires --hour")
    if args.after_publication and not args.scoped:
        parser.error("--after-publication requires --hour and --scoped")
    if args.delayed and not (args.scoped and args.hour == "pilot"):
        parser.error("--delayed requires --hour pilot and --scoped")
    if args.audit_requests and not args.scoped:
        parser.error("--audit-requests requires --scoped")
    if args.wait_for_source and (not args.delayed or args.after_publication):
        parser.error("--wait-for-source requires --delayed and independent offers")
    if args.compare_native and (args.hour or args.only):
        parser.error("--compare-native requires paired overload trials")
    if args.hour:
        assert args.workers == HOUR["directory_workers"] and args.only != "legacy"
        assert all(HOUR[k] == LOAD[k] for k in ("outage_seconds", "slow_receiver_ms"))
        plan = ARRIVALS["offers"]["disk_hour"]
        duration = HOUR["pilot_seconds"] if args.hour == "pilot" else plan["seconds"]
        (rate,) = plan["per_second"]
        expected = HOUR["expected"]
        distinct = CONCURRENT["hour"]["verified_distinct"]
        if args.additional_rate:
            rates = json.loads(
                (
                    Path(__file__).resolve().parents[1]
                    / "native/tests/fixtures/portable-rates.json"
                ).read_bytes()
            )
            rate = args.additional_rate
            expected = dict(expected, **rates["rates"][str(rate)])
            distinct = expected["bounded_records"]
        assert expected["admissions"] == rate * plan["seconds"]
        assert distinct == 2 * expected["admissions"]
        result = measure(
            args.candidate.resolve(),
            True,
            duration,
            rate,
            args.workers,
            True,
            args.scoped,
            wake=args.wake_on_write,
            after_publication=args.after_publication,
            delayed=args.delayed,
            ready_delay_ms=LATENCY["independent_ready_delay_ms"] if args.wait_for_source else 0,
        )
        print(
            json.dumps(
                dict(
                    cpus=cpus,
                    hour=args.hour,
                    scoped=args.scoped,
                    additional_rate=args.additional_rate,
                    **result,
                )
            ),
            flush=True,
        )
        m = result["metrics"]
        e = result["evidence"]
        assert m["full_rate"] and m["verified"] == duration * rate
        assert not m["client_missed"] and not m["refused"]
        if args.audit_requests or args.wait_for_source:
            expected_count = OFFERS["expected"]["observations_per_admission"]
            assert m["acquisition_requests_per_job"] == {expected_count: m["verified"]}
            assert m["robots_requests"] >= len(m["site_counts"])
            assert m["bounded_requests"] == e["eligible_versions"] + m["robots_requests"]
        if args.scoped:
            assert e["watch_by_cutoff"] == len(HOUR["watches"]) * (
                1 + duration // HOUR["period_seconds"]
            )
            assert result["shipper_result"]["publication"]["queues_empty"]
            assert result["offline_replay"]["keys"] == m["verified"]
            assert (
                e["short_lived_missed"]
                == e["repeated_observations"]
                == CONCURRENT["hour"]["repeated_observations"]
            )
            assert e["all_verified_versions"] == e["eligible_versions"]
            editions = e["offer_editions"]
            assert (
                editions["current"]
                == m["verified"] * OFFERS["expected"]["observations_per_admission"]
            )
            assert (
                editions["later"]
                == editions["older_after_publication"]
                == editions["older_before_publication"]
                == 0
            )
        if args.hour == "full":
            if args.scoped:
                assert e["all_verified_versions"] == distinct
            assert m["verified"] == expected["admissions"] == result["offline_replay"]["keys"]
            assert e["verified_batches"] == expected["admissions"] + expected["watch_versions"]
            assert e["eligible_versions"] == expected["bounded_records"]
        return
    arms = [(args.prior, args.compare_native), (args.candidate, True)]
    seconds, rate = (9, 8) if args.quick else (LOAD["seconds"], LOAD["offers_per_second"])
    for pair in range(args.pairs):
        for binary, portable in arms[:: (-1 if pair % 2 else 1)]:
            if args.only and portable != (args.only == "portable"):
                continue
            result = measure(
                binary.resolve(), portable, seconds, rate, args.workers, wake=args.wake_on_write
            )
            if not args.quick:
                assert result["evidence"]["eligible_versions"] == LOAD["eligible_versions"]
            if args.compare_native:
                result["arm"] = "prior" if binary == args.prior else "candidate"
            print(
                json.dumps(dict(pair=pair + 1, cpus=cpus, quick=args.quick, **result)), flush=True
            )


if __name__ == "__main__":
    main()
