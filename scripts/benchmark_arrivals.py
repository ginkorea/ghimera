"""Fixed-rate synthetic admissions with independent receipt checking and slot release."""

import argparse
import gzip
import hashlib
import json
import os
import subprocess
import tempfile
import time
from collections import Counter, deque
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path

from benchmark_service import usage, write_calls
from control_delegation import read_items
from control_fixtures import UnixConnection, request
from control_turnover import requests
from profile_target import SCOPE, block_counters, block_device, group_stats, start_group
from sustained_report import LIMITS, ROOT, digest, distribution
from test_service_command import fixture

PLAN = json.loads((ROOT / "native/tests/fixtures/resilience-arrivals.json").read_bytes())
POLICY = PLAN["admission"]
EXPECTED = PLAN["expected_per_admission"]
SOURCES = json.loads((ROOT / "native/tests/fixtures/resilience-arrival-evidence.json").read_bytes())


def site_urls(site):
    return {f"https://{site}.test/{path.format(site=site)}" for path in EXPECTED["paths"]}


def published_pages(edits):
    pages = {}

    def add(url, template, **values):
        title = template["title"].format(**values)
        body = template["html"].format(**values).encode()
        pages[url, title] = (
            template["text"].format(**values),
            body,
            hashlib.sha256(body).hexdigest(),
            values.get("edition"),
        )

    for site in PLAN["synthetic_sites"]:
        for path in EXPECTED["paths"]:
            page = path.format(site=site)
            add(f"https://{site}.test/{page}", SOURCES["initial"], site=site, page=page)
    for edition in range(1, edits + 1):
        add(SOURCES["changed"]["url"], SOURCES["changed"], edition=edition)
    return pages


def check_page(pages, row, directory=None):
    text, body, sha, edition = pages[row["url"], row["title"]]
    assert row["text"] == text and row["watch"]["body_sha256"] == sha
    if directory is not None:
        source = row["provider_record"]["raw"]
        assert source["sha256"] == sha and source["bytes"] == len(body)
        assert gzip.decompress((directory / source["key"]).read_bytes()) == body
    return edition


def admit(sock, config, number):
    payload = dict(
        configuration_id=config["id"],
        revision=config["revision"],
        idempotency_key=f"arrival-{number}",
    )
    with closing(UnixConnection(sock)) as conn:
        conn.request(
            "POST", "/v1/collections", json.dumps(payload), {"Content-Type": "application/json"}
        )
        response = conn.getresponse()
        body = json.load(response)
        if response.status == 202:
            return body["id"], None
        assert response.status == 409 and body["error"] in POLICY["refusals"], body
        return None, body["error"]


def settle(sock, job, scheduled, *, with_requests=False):
    # A fresh bounded mission has exactly one run. Measure native times even
    # when the single receipt reader falls behind the collection workers.
    route = "collections/" + job
    deadline = time.monotonic() + 60
    while True:
        result = request(sock, route + "/runs/0000000000000001")
        state = result["state"]
        if state == "completed":
            break
        assert state in ("queued", "running") and time.monotonic() < deadline, result
        time.sleep(0.002)
    feed = result["receipt"]["feed"]
    assert feed["written"] == len(EXPECTED["paths"]) and not feed["delivery_pending"]
    request(sock, route + "/actions", dict(action="forget", idempotency_key="forget"), 202)
    start = result["queued_at"]
    assert start <= result["started_at"] <= result["finished_at"]
    times = (
        result["started_at"] - start,
        result["finished_at"] - start,
        time.monotonic() - scheduled,
    )
    if not with_requests:
        return times
    hosts = result["receipt"]["hosts"]
    return (
        times,
        sum(host["requests"] for host in hosts),
        sum(host.get("robots_requests", 0) for host in hosts),
    )


def verify(binary, state, accepted, *, edits=0):
    pages = published_pages(edits)
    changes = Counter()
    assert accepted and {p.name for p in (state / "missions").iterdir()} == accepted.keys()
    for job, site in accepted.items():
        directory = state / "missions" / job
        rows = read_items(directory)
        urls = site_urls(site)
        assert len(rows) == len(urls) and {r["url"] for r in rows} == urls
        assert (
            {r["version"] for r in rows}
            == {EXPECTED["version"]}
            == {SOURCES["independent_version"]}
        )
        for row in rows:
            if edition := check_page(pages, row, directory):
                changes[edition] += 1
    audit = json.loads(subprocess.check_output([binary, "maintenance", "audit", state]))
    assert (
        audit["database"] == "ok" and audit["pending_deliveries"] == EXPECTED["pending_after_drain"]
    )
    assert audit["checked_originals"] == len(accepted) * len(EXPECTED["paths"])
    deliveries = [changes[n] for n in range(1, edits + 1)]
    minimum = SOURCES["changed"]["required_per_edit"]["bounded_minimum"]
    assert all(n >= minimum for n in deliveries)
    return dict(
        records=audit["checked_originals"],
        state_bytes=audit["bytes"],
        byte_matches=len(accepted) * len(EXPECTED["paths"]),
        deliveries_per_edit=deliveries,
    )


def replay(f, keys, *service_options):
    before = requests(f)
    start = time.monotonic()
    with f.running(*service_options):
        assert f.http("GET", "/health")["jobs"] == 0
        for config, number, expected in keys:
            assert admit(f.sock, config, number) == (expected, None)
        retained = f.http("GET", "/health")["jobs"]
    added = requests(f) - before
    proof = PLAN["replay_after_restart"]
    assert added == proof["new_requests"] and retained == proof["retained_slots"]
    return dict(
        keys=len(keys),
        new_requests=added,
        retained=retained,
        seconds=round(time.monotonic() - start, 3),
    )


def sample(pid, elapsed, sent, accepted, settled):
    proc = Path("/proc") / str(pid)
    rss = int((proc / "status").read_text().split("VmRSS:")[1].split()[0])
    descriptors = len(list((proc / "fd").iterdir()))
    assert descriptors <= LIMITS["max_fds"] and rss <= LIMITS["max_rss_kib"]
    return dict(
        elapsed=round(elapsed, 3),
        submitted=sent,
        admitted=accepted,
        settled=settled,
        rss_kib=rss,
        fds=descriptors,
    )


def drive(
    f,
    proc,
    pool,
    seconds,
    rate,
    device=None,
    *,
    keys=None,
    sample_seconds=0,
    clock=None,
    retained_elsewhere=0,
    on_offer=None,
    on_admission=None,
    ready_delay_ms=0,
    declined=None,
):
    timing = dict(source_ready_delay_ms=ready_delay_ms) if ready_delay_ms else {}
    configs = [
        request(
            f.sock,
            "configurations",
            dict(id=name, mode="mission", recipe=name, max_requests=50, max_seconds=60, **timing),
            201,
        )
        for name in f.names
    ]
    committed, refusals = {}, Counter()
    pending = deque()
    finished, drift, samples, submissions = [], [], [], []
    cpu0, _, written = usage(proc.pid)
    calls, chars = write_calls(proc.pid)
    missed = queued = retained = active = 0
    total = seconds * rate
    initial = block_counters(device) if device is not None else None
    start = next_sample = clock if clock is not None else time.monotonic()
    for number in range(total):
        due = start + number / rate
        if (pause := due - time.monotonic()) > 0:
            time.sleep(pause)
        if on_offer is not None:
            # Charge any wait to the original offer and the unchanged cutoff.
            on_offer(number)
        now = time.monotonic()
        if now >= start + seconds or (now - due) * rate > POLICY["max_client_backlog"]:
            missed += 1
            if declined is not None:
                declined[number] = "client_missed"
            continue
        drift.append(1000 * (now - due))
        config = configs[number % len(configs)]
        job, error = admit(f.sock, config, number)
        submissions.append(1000 * (time.monotonic() - now))
        if error:
            refusals[error] += 1
            if declined is not None:
                declined[number] = error
        else:
            assert job not in committed
            if on_admission is not None:
                on_admission(number)
            committed[job] = config["id"]
            if keys is not None:
                keys.append((config, number, job))
            pending.append(pool.submit(settle, f.sock, job, due, with_requests=True))
        while pending and pending[0].done():
            finished.append(pending.popleft().result())
        assert len(pending) <= PLAN["retained_jobs"] + 1
        if now >= next_sample:
            health = f.http("GET", "/health")
            next_sample = now + 0.25
            queued = max(queued, health["states"].get("queued", 0))
            retained = max(retained, health["jobs"])
            active = max(active, health["active"])
            if sample_seconds and now - start >= len(samples) * sample_seconds:
                samples.append(
                    sample(
                        proc.pid, now - start, number + 1 - missed, len(committed), len(finished)
                    )
                )
    finished.extend(future.result() for future in pending)
    end = time.monotonic()
    io = {}
    if initial is not None:
        final = block_counters(device)
        if initial.keys() != final.keys() or any(final[k] < v for k, v in initial.items()):
            raise RuntimeError("host block counters reset during the trial")
        delta = {k: final[k] - v for k, v in initial.items()}
        io["host_io"] = dict(device=device, seconds=round(end - start, 3), **delta)
    assert f.http("GET", "/health")["jobs"] == retained_elsewhere
    cpu, peak, writes = usage(proc.pid)
    # Retain both the final kernel reading and the largest live observation.
    observed_peak = max([peak, *(s["rss_kib"] for s in samples)])
    after, logical = write_calls(proc.pid)
    assert (
        len(finished) == len(committed) and total == len(finished) + sum(refusals.values()) + missed
    )
    assert active <= LIMITS["max_active"] and queued <= LIMITS["max_queued"]
    assert retained <= PLAN["retained_jobs"] and observed_peak <= LIMITS["max_rss_kib"]
    timings, requests_per_job, robots = zip(*finished, strict=True)
    queue, completion, release = (
        distribution([v * 1000 for v in values]) for values in zip(*timings, strict=True)
    )
    assert all(len(EXPECTED["paths"]) <= n <= 50 for n in requests_per_job)
    return committed, dict(
        seconds=seconds,
        per_second=rate,
        offered=total,
        client_missed=missed,
        refused=refusals,
        verified=len(finished),
        full_rate=len(finished) == total,
        site_counts=Counter(committed.values()),
        verified_per_second=round(len(finished) / max(seconds, end - start), 3),
        drain_ms=round(1000 * max(0, end - start - seconds), 3),
        client_lag_ms=distribution(drift),
        submission_ms=distribution(submissions),
        bounded_requests=sum(requests_per_job),
        robots_requests=sum(robots) or None,
        acquisition_requests_per_job=(
            Counter(n - r for n, r in zip(requests_per_job, robots, strict=True))
            if any(robots)
            else None  # Older collectors report totals only.
        ),
        requests_per_job=Counter(requests_per_job),
        queue_ms=queue,
        completion_ms=completion,
        offer_to_release_ms=release,
        peak_kib=observed_peak,
        kernel_peak_kib=peak,
        cpu_seconds=round(cpu - cpu0, 3),
        write_bytes=writes - written,
        write_chars=logical - chars,
        write_syscalls=after - calls,
        sampled_peak=dict(retained=retained, queued=queued, active=active),
        samples=samples,
        **io,
    )


def measure(binary, seconds, rate, device=None, *, replay_keys=False, sample_seconds=0):
    with fixture(binary) as f:
        assert list(f.names) == PLAN["synthetic_sites"]
        f.settings(f"""[jobs]
max_active_jobs={LIMITS["max_active"]}
max_jobs={PLAN["retained_jobs"]}
max_queued={LIMITS["max_queued"]}
[resources]
max_active={LIMITS["max_active"]}
max_per_host={PLAN["active_per_host"]}
""")
        for name in f.names:
            with (f.root / f"{name}.toml").open("a") as recipe:
                recipe.write(f"\n[pace]\nhourly_cap={PLAN['hourly_cap_per_site']}\n")
            f.free(name)
        keys = [] if replay_keys else None
        with f.running() as proc, ThreadPoolExecutor(max_workers=1) as pool:
            committed, metrics = drive(
                f, proc, pool, seconds, rate, device, keys=keys, sample_seconds=sample_seconds
            )
        if sample_seconds:
            assert len(metrics["samples"]) * sample_seconds == seconds
        if keys is not None:
            assert len(keys) == len(committed)
            metrics["replay"] = replay(f, keys)
        return dict(metrics, **verify(binary, f.root / "state", committed))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path, nargs="+")
    parser.add_argument("--profile", choices=PLAN["offers"], default="short")
    parser.add_argument("--pairs", type=int, default=1)
    parser.add_argument(
        "--block-device",
        type=block_device,
        help="measure host-wide block I/O during each timed trial",
    )
    parser.add_argument(
        "--constrained",
        action="store_true",
        help="require the dedicated limits in resilience-scope.json and record aggregate counters",
    )
    args = parser.parse_args()
    if not __debug__ or args.pairs < 1:
        parser.error("enable assertions and use at least one repetition")
    plan = PLAN["offers"][args.profile]
    # Account for the mission directory hierarchy as well as the small files.
    space = os.statvfs(tempfile.gettempdir())
    offers = max(plan["per_second"]) * plan["seconds"]
    if space.f_files and space.f_favail < 16 * offers:
        parser.error(
            "insufficient scratch inodes, choose a private TMPDIR or check-memory-arrivals.sh"
        )
    group = json.loads(SCOPE.read_bytes()) if args.constrained else None
    for rate in plan["per_second"]:
        for pair in range(args.pairs):
            for binary in args.binaries[:: (-1 if pair % 2 else 1)]:
                initial = start_group(group) if group else None
                result = measure(
                    binary.resolve(),
                    plan["seconds"],
                    rate,
                    args.block_device,
                    replay_keys=plan.get("replay", False),
                    sample_seconds=plan.get("sample_seconds", 0),
                )
                if group:
                    result["cgroup"] = dict(initial, final=group_stats(group))
                print(
                    json.dumps(
                        dict(
                            binary_sha256=digest(binary),
                            profile=args.profile,
                            pair=pair + 1,
                            **result,
                        )
                    ),
                    flush=True,
                )
