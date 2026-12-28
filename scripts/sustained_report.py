"""Validate one continuous native workload log. Never add elapsed time across runs."""

import argparse
import hashlib
import json
import math
import re
import statistics
from datetime import UTC, datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
INVENTORY = ROOT / "native/tests/fixtures/resilience.json"
LIMITS = json.loads(INVENTORY.read_bytes())["mixed"]
INPUTS = {
    "scripts/benchmark_artifacts.py",
    "scripts/check-evidence-pressure.sh",
    "scripts/check-recovery.sh",
    "scripts/evidence_pressure.py",
    "scripts/recovery_trial.py",
    "native/tests/control_receivers.py",
    "native/tests/control_resilience.py",
    "native/tests/test_service_command.py",
    "native/tests/fixtures/research_golden.json",
}
CHECKS = {
    "provider_timeout",
    "test_storage_contention_and_worker_exit_are_isolated",
    "test_catalog_activation_preserves_running_work",
    "test_shared_resources",
    "test_delivery_backpressure_defers_standing_work_but_not_private_missions",
    "test_research_questions_run_as_processes_of_their_own",
}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def require(ok, detail):
    if not ok:
        raise ValueError(detail)


def check_header(start, binary, root=ROOT):
    require(start["event"] == "start", "missing run header")
    require(start["binary_sha256"] == digest(binary), "binary mismatch")
    require(start["inventory"] == digest(INVENTORY) and start["limits"] == LIMITS, "limit mismatch")
    require(start["harness_sha256"] == digest(root / "scripts/sustained.py"), "harness mismatch")
    require(start["inputs"] == {key: digest(root / key) for key in INPUTS}, "fixture mismatch")
    require(re.fullmatch("[0-9a-f]{40}", start["revision"]), "invalid revision")
    require(re.fullmatch("[0-9a-f]{64}", start["settings"]), "invalid settings digest")
    require(start["hardware"]["system"] == "Linux", "expected Linux")
    require(start["hardware"]["machine"] in {"x86_64", "aarch64"}, "unknown platform")
    require(
        start["cores"] > 0 and min(start["seconds"], start["restart_seconds"]) > 0, "invalid setup"
    )
    require(
        start["load"] == {"watch_seconds": 60, "missions": 6, "research": 1, "pause_seconds": 12},
        "workload mismatch",
    )
    require(start["fault_interval_seconds"] == 7200, "fault interval mismatch")


def distribution(values):
    if not values:
        return None
    values = sorted(values)
    return {
        "median": round(statistics.median(values), 3),
        "p95": round(values[math.ceil(0.95 * len(values)) - 1], 3),
        "max": round(values[-1], 3),
    }


def check_sample(start, sample, previous):
    monotonic = ("cpu", "write_chars", "write_bytes", "peak_kib", "max_fds", "queue_peak")
    for key in monotonic:
        require(sample[key] >= previous.get(key, 0), "counter decreased")
    require(sample["edits"] == previous.get("edits", 0) + 1, "duplicate or missing watch edit")
    require(sample["waves"] > previous.get("waves", 0), "no mixed work between edits")
    require(0 < sample["polls"] <= LIMITS["max_watch_polls"], "edit outside freshness target")
    require(
        0 < sample["elapsed"] - previous.get("elapsed", 0) <= 60 * LIMITS["max_watch_polls"] + 5,
        "monitoring gap",
    )
    require(
        abs(sample["at"] - start["at"] - sample["elapsed"]) < 5,
        "wall and monotonic clocks disagree",
    )
    require(
        max(sample["rss_kib"], sample["peak_kib"]) <= LIMITS["max_rss_kib"],
        "memory ceiling exceeded",
    )
    require(sample["max_fds"] <= LIMITS["max_fds"], "descriptor ceiling exceeded")
    require(sample["queue_peak"] <= LIMITS["max_queued"], "queue limit exceeded")
    for field in ("rss_kib", "drain_ms", "delay_ms", "temp_bytes", "due_lag_ms"):
        require(math.isfinite(sample[field]) and sample[field] >= 0, "invalid sample")


def check_end(end, starts, samples, faults, start):
    require(end["seconds"] >= start["seconds"] and end["audit"] == "ok", "incomplete final audit")
    require(
        end["starts"] == len(starts) and end["kills"] == len(starts) // 2, "restart count mismatch"
    )
    require(end["faults"] is start["with_faults"], "fault mode mismatch")
    if start["with_faults"]:
        require(len(faults) >= math.ceil(start["seconds"] / 7200), "missing fault cycles")
    last = samples[-1]
    require(
        last["elapsed"] == end["seconds"] and last["edits"] == end["edits"], "edit total mismatch"
    )
    require(
        end["research"] == last["waves"] and end["missions"] == 6 * last["waves"],
        "mission total mismatch",
    )
    require(
        end["verified_archives"] == end["research"]
        and end["verified_mission_records"] == 2 * end["missions"],
        "evidence count mismatch",
    )
    for key in ("peak_kib", "max_fds", "queue_peak", "cpu", "write_chars", "write_bytes"):
        require(last[key] == end[key], "final resource counters disagree")
    delay = distribution([r["delay_ms"] for r in samples])
    require(
        end["watch"] == {"median_ms": delay["median"], "p95_ms": delay["p95"]},
        "watch latency mismatch",
    )


def utc(value):
    return datetime.fromtimestamp(value, UTC).isoformat(timespec="seconds")


def project_writes(sample):
    """Extrapolate only sampled controller writes, never evidence or qualification."""
    seconds = sample["elapsed"]
    waves = sample["waves"]
    return {
        "observed_seconds": seconds,
        "completed_waves": waves,
        "counters": {
            key: {
                "measured_bytes": sample[key],
                "bytes_per_wave": sample[key] / waves,
                "estimated_4h_bytes": sample[key] * 14400 / seconds,
                "estimated_24h_bytes": sample[key] * 86400 / seconds,
            }
            for key in ("write_chars", "write_bytes")
        },
    }


def report(log, binary, physical=False, *, fixture_root=ROOT, project=False):
    data = log.read_bytes()
    require(data.endswith(b"\n"), "empty or truncated log")
    events = [json.loads(line) for line in data.splitlines()]
    start = events[0]
    check_header(start, binary, fixture_root)
    starts, samples, faults = [], [], []
    end = None
    for event in events[1:]:
        require(end is None, "unexpected data after completion")
        kind = event["event"]
        if kind == "ready":
            require(
                not starts or (samples and starts[-1]["at"] < samples[-1]["at"]),
                "empty service interval",
            )
            starts.append(event)
        elif kind == "sample":
            require(starts and event["at"] >= starts[-1]["at"], "service not ready")
            check_sample(start, event, samples[-1] if samples else {})
            samples.append(event)
        elif kind == "faults":
            checks = event["checks"]
            require(
                len(checks) == len(CHECKS)
                and {c["case"] for c in checks if c["event"] == "passed"} == CHECKS,
                "fault cycle incomplete",
            )
            require(
                re.fullmatch("[0-9a-f]{64}", event["log_sha256"]) and 0 < event["seconds"] <= 1200,
                "invalid fault cycle",
            )
            beginning = event["at"] - event["seconds"]
            target = start["at"] + 7200 * len(faults)
            require(
                -5 <= beginning - target <= 185 * (1 + len(faults)), "fault cycle out of sequence"
            )
            faults.append(event)
        elif kind == "passed":
            require(samples, "no measured work")
            check_end(event, starts, samples, faults, start)
            end = event
        else:
            raise ValueError("unknown event or concatenated logs")
    latest = samples[-1] if samples else {}
    elapsed = latest.get("elapsed", 0)
    full = bool(
        end
        and physical
        and start["with_faults"]
        and start["seconds"] >= LIMITS["seconds"]
        and latest["at"] - start["at"] >= LIMITS["seconds"]
        and len(starts) > 1
        and end["kills"] > 0
    )
    result = dict(
        schema="ghimera.sustained-report/1",
        log_sha256=hashlib.sha256(data).hexdigest(),
        run={
            k: start[k]
            for k in (
                "revision",
                "binary_sha256",
                "inventory",
                "settings",
                "harness_sha256",
                "cores",
                "seconds",
                "restart_seconds",
                "with_faults",
            )
        },
        hardware={k: start["hardware"][k] for k in ("system", "machine", "release")},
        physical_declared=physical,
        started=utc(start["at"]),
        last_observation=utc(latest["at"]) if latest else None,
        elapsed_seconds=round(elapsed, 3),
        status="completed" if end else "incomplete",
        physical_24h_passed=full,
        starts=len(starts),
        fault_cycles=len(faults),
        edits=len(samples),
        waves=latest.get("waves", 0),
        queue_peak=latest.get("queue_peak"),
        startup_ms=distribution([r["startup_ms"] for r in starts]),
        first_idle_second_cpu=distribution([r["idle_cpu_seconds"] for r in starts]),
        startup_write_bytes=distribution([r["startup_writes"] for r in starts]),
        observations={
            k: distribution([r[k] for r in samples])
            for k in ("polls", "delay_ms", "due_lag_ms", "drain_ms", "rss_kib", "temp_bytes")
        },
        service={
            k: latest.get(k) for k in ("cpu", "peak_kib", "max_fds", "write_chars", "write_bytes")
        },
    )
    if project:
        require(samples, "write projection needs at least one completed sample")
        result["write_projection"] = project_writes(latest)
    if end:
        result["settled"] = {
            k: end[k]
            for k in (
                "missions",
                "research",
                "wave",
                "drain",
                "kills",
                "verified_archives",
                "verified_mission_records",
                "verification_seconds",
                "retained_bytes",
                "other_bytes",
                "audit",
            )
        }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument(
        "--project-writes",
        action="store_true",
        help="Estimate four-hour and daily controller writes at the last sample's average rate",
    )
    parser.add_argument(
        "--physical",
        action="store_true",
        help="Operator attests that the log is from a physical target",
    )
    parser.add_argument(
        "--require-24h",
        action="store_true",
        help="Fail unless the measured physical duration and final checks pass",
    )
    args = parser.parse_args()
    try:
        result = report(args.log, args.binary, args.physical, project=args.project_writes)
    except (ValueError, OSError, KeyError, IndexError, TypeError, OverflowError) as error:
        parser.error(
            str(error) if type(error) is ValueError else "invalid or missing qualification data"
        )
    print(json.dumps(result, indent=2, allow_nan=False))
    if args.require_24h and not result["physical_24h_passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
