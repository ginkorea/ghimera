"""Fixed-rate synthetic admissions with independent receipt checking and slot release."""

import argparse
import json
import subprocess
import time
from collections import Counter, deque
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path

from benchmark_service import usage, write_calls
from control_delegation import read_items
from control_fixtures import UnixConnection, request
from profile_target import block_counters, block_device
from sustained_report import LIMITS, ROOT, digest, distribution
from test_service_command import fixture

PLAN = json.loads((ROOT / "native/tests/fixtures/resilience-arrivals.json").read_bytes())
POLICY = PLAN["admission"]
EXPECTED = PLAN["expected_per_admission"]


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


def settle(sock, job, scheduled):
    # A fresh bounded mission has exactly one run. Measure native times even
    # when the single receipt reader falls behind the collection workers.
    route = "collections/" + job
    deadline = time.monotonic() + 60
    while True:
        result = request(sock, route + "/runs/0000000000000001")
        state = result["state"]
        if state == "completed":
            break
        assert state in ("queued", "running") and time.monotonic() < deadline, state
        time.sleep(0.002)
    feed = result["receipt"]["feed"]
    assert feed["written"] == len(EXPECTED["paths"]) and not feed["delivery_pending"]
    request(sock, route + "/actions", dict(action="forget", idempotency_key="forget"), 202)
    start = result["queued_at"]
    assert start <= result["started_at"] <= result["finished_at"]
    return (
        result["started_at"] - start,
        result["finished_at"] - start,
        time.monotonic() - scheduled,
    )


def verify(binary, state, accepted):
    assert accepted and {p.name for p in (state / "missions").iterdir()} == accepted.keys()
    for job, site in accepted.items():
        rows = read_items(state / "missions" / job)
        urls = {f"https://{site}.test/{path.format(site=site)}" for path in EXPECTED["paths"]}
        assert len(rows) == len(urls) and {r["url"] for r in rows} == urls
        assert {r["version"] for r in rows} == {EXPECTED["version"]}
    audit = json.loads(subprocess.check_output([binary, "maintenance", "audit", state]))
    assert (
        audit["database"] == "ok" and audit["pending_deliveries"] == EXPECTED["pending_after_drain"]
    )
    assert audit["checked_originals"] == len(accepted) * len(EXPECTED["paths"])
    return dict(records=audit["checked_originals"], state_bytes=audit["bytes"])


def drive(f, proc, pool, seconds, rate, device=None):
    configs = [
        request(
            f.sock,
            "configurations",
            dict(id=name, mode="mission", recipe=name, max_requests=50, max_seconds=60),
            201,
        )
        for name in f.names
    ]
    committed, refusals = {}, Counter()
    pending = deque()
    finished, drift = [], []
    cpu0, _, written = usage(proc.pid)
    calls, chars = write_calls(proc.pid)
    missed = queued = retained = active = 0
    total = seconds * rate
    initial = block_counters(device) if device is not None else None
    start = next_sample = time.monotonic()
    for number in range(total):
        due = start + number / rate
        if (pause := due - time.monotonic()) > 0:
            time.sleep(pause)
        now = time.monotonic()
        if now >= start + seconds or (now - due) * rate > POLICY["max_client_backlog"]:
            missed += 1
            continue
        drift.append(1000 * (now - due))
        config = configs[number % len(configs)]
        job, error = admit(f.sock, config, number)
        if error:
            refusals[error] += 1
        else:
            assert job not in committed
            committed[job] = config["id"]
            pending.append(pool.submit(settle, f.sock, job, due))
        while pending and pending[0].done():
            finished.append(pending.popleft().result())
        assert len(pending) <= PLAN["retained_jobs"] + 1
        if now >= next_sample:
            health = f.http("GET", "/health")
            next_sample = now + 0.25
            queued = max(queued, health["states"].get("queued", 0))
            retained = max(retained, health["jobs"])
            active = max(active, health["active"])
    finished.extend(future.result() for future in pending)
    end = time.monotonic()
    io = {}
    if initial is not None:
        final = block_counters(device)
        if initial.keys() != final.keys() or any(final[k] < v for k, v in initial.items()):
            raise RuntimeError("host block counters reset during the trial")
        delta = {k: final[k] - v for k, v in initial.items()}
        io["host_io"] = dict(device=device, seconds=round(end - start, 3), **delta)
    assert f.http("GET", "/health")["jobs"] == 0
    cpu, peak, writes = usage(proc.pid)
    after, logical = write_calls(proc.pid)
    assert (
        len(finished) == len(committed) and total == len(finished) + sum(refusals.values()) + missed
    )
    assert active <= LIMITS["max_active"] and queued <= LIMITS["max_queued"]
    assert retained <= PLAN["retained_jobs"] and peak <= LIMITS["max_rss_kib"]
    queue, completion, release = (
        distribution([v * 1000 for v in values]) for values in zip(*finished, strict=True)
    )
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
        queue_ms=queue,
        completion_ms=completion,
        offer_to_release_ms=release,
        peak_kib=peak,
        cpu_seconds=round(cpu - cpu0, 3),
        write_bytes=writes - written,
        write_chars=logical - chars,
        write_syscalls=after - calls,
        sampled_peak=dict(retained=retained, queued=queued, active=active),
        **io,
    )


def measure(binary, seconds, rate, device=None):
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
        with f.running() as proc, ThreadPoolExecutor(max_workers=1) as pool:
            committed, metrics = drive(f, proc, pool, seconds, rate, device)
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
    args = parser.parse_args()
    if not __debug__ or args.pairs < 1:
        parser.error("enable assertions and use at least one repetition")
    plan = PLAN["offers"][args.profile]
    for rate in plan["per_second"]:
        for pair in range(args.pairs):
            for binary in args.binaries[:: (-1 if pair % 2 else 1)]:
                result = measure(binary.resolve(), plan["seconds"], rate, args.block_device)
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
