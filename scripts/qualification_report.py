"""Read a completed local qualification directory without exposing private paths."""

import argparse
import json
import os
import platform
import re
import statistics
import subprocess
from collections import Counter, defaultdict
from itertools import pairwise
from pathlib import Path

import qualification_portable
from benchmark import CASES
from sustained_report import LIMITS, ROOT, digest, distribution, report, require

FIXTURES = ROOT / "native/tests/fixtures"
SUITES = {
    "ghn_tests",
    "ghn_control",
    "ghn_service_command",
    "ghn_watch_command",
    "ghn_golive_api",
    "ghn_records_python",
}


def around(*names):
    return {f"{when}-{name}" for name in names for when in ("before", "after")}


FAULTS = {
    "boundaries": around(
        "write",
        "sync",
        "publish",
        "reclaim",
        "admit",
        "enqueue",
        "deliver",
        "ack",
        "debit",
        "return",
        "release",
    )
    | {"size", "quota"},
    "transfers": around("append", "flush", "checkpoint", "original")
    | {"quota-original", "substitute", "expired", "ignored", "stale-final"},
    "capacity": around("retire", "archive")
    | {
        "archive-" + key
        for key in json.loads((FIXTURES / "resilience-delegation.json").read_bytes())[
            "invalid_archives"
        ]
    }
    | {"expired", "substituted", "pause", "cancel", "drain"},
    "versions": {
        "cdx",
        "cdxj",
        "before_commit",
        "after_commit",
        "replaced",
        "replaced_pinned",
        "damaged_checkpoint",
    },
}


def inputs(baseline):
    def git(*args):
        return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()

    files = [
        *sorted(FIXTURES.glob("resilience*.json")),
        *sorted(FIXTURES.glob("portable*.json")),
        *sorted(FIXTURES.glob("archive*.json")),
        ROOT / "examples/qualification-window.json",
        FIXTURES / "artifacts/inventory.json",
        FIXTURES / "delegation.json",
        FIXTURES / "retention.hosts",
    ]
    return dict(
        revision=git("rev-parse", "HEAD"),
        engine_revision=git("log", "-1", "--format=%H", "--", "native/src"),
        native_tree=git("rev-parse", "HEAD:native/src"),
        test_tree=git("rev-parse", "HEAD:native/tests"),
        scripts_tree=git("rev-parse", "HEAD:scripts"),
        endurance_seconds=int(os.getenv("GHIMERA_ENDURANCE_SECONDS", "3600")),
        tracked_changes=bool(git("status", "--porcelain", "--untracked-files=no")),
        previous_sha256={name: digest(baseline / name) for name in ("ghimera-native", "ghn_tests")},
        installed_previous_sha256=digest(
            Path(os.environ["GHIMERA_PREVIOUS_PACKAGE"]) / "bin/ghimera-native"
        )
        if os.getenv("GHIMERA_PREVIOUS_PACKAGE")
        else None,
        fixtures={str(p.relative_to(ROOT)): digest(p) for p in files},
        platform=dict(
            system=platform.system(),
            machine=platform.machine(),
            release=platform.release(),
            python=platform.python_version(),
            logical_cpus=os.cpu_count(),
            affinity=len(os.sched_getaffinity(0)),
            memory_bytes=os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE"),
        ),
        strace_sha256=digest(Path(os.environ["GHIMERA_QUALIFICATION_STRACE"]))
        if os.getenv("GHIMERA_QUALIFICATION_STRACE")
        else None,
        clang_checks=os.getenv("GHIMERA_CLANG_CHECKS") == "1",
    )


def build_info(directory):
    (compiler,) = (directory / "CMakeFiles").glob("*/CMakeCXXCompiler.cmake")
    cache = (directory / "CMakeCache.txt").read_text()
    (build,) = re.findall(r"^CMAKE_BUILD_TYPE:STRING=(\w+)$", cache, re.M)
    (compiler_name,) = re.findall(
        r'^set\(CMAKE_CXX_COMPILER_ID "(\w+)"\)', compiler.read_text(), re.M
    )
    (version,) = re.findall(
        r'^set\(CMAKE_CXX_COMPILER_VERSION "([\w.]+)"\)', compiler.read_text(), re.M
    )
    return dict(
        build=build,
        compiler=compiler_name,
        version=version,
        options=dict(re.findall(r"^GHN_(\w+):BOOL=(ON|OFF)$", cache, re.M)),
    )


def rows(path):
    return [json.loads(line) for line in path.read_text().splitlines() if line.startswith("{")]


def verify_compaction(path):
    results = rows(path)
    first, compaction = results[:2], results[2:]
    require(
        first
        == [
            dict(compressed_on_commit=1, verified_restarts=2),
            dict(standing_on_commit=56, verified_restarts=2),
        ],
        "missing first-commit receipt or rollback checks",
    )
    require(
        [(case["point"], case["committed_at_crash"]) for case in compaction]
        == [("before-compact", 0), ("after-compact", 25)]
        and all(
            case["runs"] == 56
            and case["receipts"] == 53
            and case["deliveries"] == 57
            and case["unchanged_requests"] == 113
            and case["bytes_saved"] > 0
            for case in compaction
        ),
        "incomplete compaction trial",
    )
    return first, compaction


def rehearsal(work, binary):
    late, result = rows(work / "qualification-window.jsonl")
    report = result["verified"]
    plan = report["plan"]
    build = plan["build"]
    capture = result["capture"]
    require(
        capture["log_sha256"] == report["log_sha256"]
        and capture["plan_sha256"] == report["plan_sha256"]
        and capture["elapsed_ms"] == report["elapsed_ms"]
        and capture["recorder"]["wchar"] >= capture["log_bytes"] > 0
        and capture["recorder"]["peak_rss_kib"] > 0,
        "missing recorder costs",
    )
    require(
        late["reason"] == "insufficient_load"
        and report["kind"] == plan["limits"]["kind"] == "rehearsal"
        and report["status"] == "verified_observations"
        and report["physical_pass"] is report["deployment_approved"] is False
        and report["unobserved_editions"] == "unknown"
        and build["package_sha256"] == digest(work / "one.tar.gz")
        and build["manifest_sha256"] == digest(work / "one/SHA256SUMS")
        and build["binary_sha256"] == digest(binary)
        and report["samples"] >= 16
        and report["elapsed_ms"] >= 15000
        and report["max_gap_ms"] <= 2000
        and report["audit"]["checked_local"] == 3
        and report["recipient"]["least_verified_in_period"]
        == dict(standing=1, mission=1, research=1),
        "incomplete trial rehearsal",
    )
    for name, count in (("standing", 2), ("mission", 2), ("research", 1)):
        mode = report["recipient"]["modes"][name]
        require(
            mode["deliveries"] == 1 and mode["originals"] == mode["records"] == count,
            "incomplete recipient recovery",
        )
    require(
        report["recipient"]["modes"]["research"]["citations"] == 3
        and {
            "log_digest_mismatch",
            "broken_sequence",
            "sample_gap",
            "joined_runs",
            "changed_plan",
            "incomplete_log",
            "reserve_breached",
            "counter_regressed",
            "recipient_verification_failed",
            "recipient_checkpoint_mismatch",
            "incomplete_local_audit",
            "changed_authorization",
        }.issubset(result["refused"]),
        "missing negative checks",
    )
    return result


def single(path):
    [value] = rows(path)
    return value


def passed(log):
    matches = re.findall(r"^(\d+) tests, 0 failures$", log.read_text(), re.M)
    require(matches and all(int(x) for x in matches), "missing native results")
    return sum(map(int, matches))


def suites(work, clang, portable=False):
    native = passed(work / "integration.log")
    sanitized = passed(work / "sanitizers.log")
    require(sanitized == native, "inconsistent sanitizer coverage")
    integration = (work / "integration.log").read_text()
    names = re.findall(r"^\d+/\d+ Testing: (\w+)$", integration, re.M)
    require(
        SUITES.issubset(names)
        and (not portable or qualification_portable.SUITES.issubset(names))
        and len(set(names)) == integration.count("Test Passed.") == len(names)
        and "skipped:" not in integration,
        "missing integration suites",
    )
    [python] = re.findall(r"^(\d+) passed in ", (work / "regression.log").read_text(), re.M)
    inventory = json.loads((work / "capabilities.json").read_bytes())
    require(
        len(inventory) == 192 and inventory == json.loads((work / "sanitized.json").read_bytes()),
        "inconsistent capability inventory",
    )
    result = dict(
        native=native,
        integration=sorted(names),
        python=int(python),
        asan_ubsan_lsan=sanitized,
        tsan=None,
        analyzed_files=None,
        capabilities=Counter(item["status"] for item in inventory.values()),
    )
    if clang:
        result["tsan"] = passed(work / "analysis.log")
        analyses = list((work / "tsan").glob("analyze-*.log"))
        require(
            analyses
            and all(
                "warning:" not in p.read_text() and "error:" not in p.read_text() for p in analyses
            ),
            "missing or failed static analysis",
        )
        result["analyzed_files"] = len(analyses)
    return result


def history(log):
    counts = defaultdict(dict)
    editions = defaultdict(set)
    edges = Counter()
    returned = Counter()
    partitions = []
    for entry in rows(log):
        kind = entry["kind"]
        require(entry["forward"] and not entry["previous"], "wrong archive variation")
        if entry.get("mode") == "research":
            name = entry["edition"]
            require(name not in editions[kind], "duplicate edition")
            editions[kind].add(name)
            edges[kind] += entry["edges"]
            if kind == "export":
                joined = entry["exhaustive"]
                require(
                    sorted(entry["omissions"]) == ["provider_window", "record_limit"]
                    and entry["rows"] == 256
                    and joined["direct_edges"] == entry["edges"] == 255
                    and joined["verified_partition_joins"] == 1793
                    and joined["edition"] == name
                    and joined["rows"] == 2049
                    and joined["usage"]["requests"] == joined["usage"]["units"] == 18,
                    "incomplete partition coverage",
                )
                partitions.append(joined)
                returned[kind] += joined["rows"]
            else:
                require(not entry["omissions"], "unexplained omission")
                returned[kind] += entry["rows"]
        if "qualified" in entry:
            mode = entry["qualified"]
            require(not entry["duplicates"] and kind not in counts[mode], "duplicate history")
            counts[mode][kind] = entry["total_rows"]
    expected = dict(warc=144, cdx=144, cdxj=144, export=4098, hls=146, vtt=12)
    require(
        counts == {k: expected for k in ("monitor", "collect", "research")},
        "incomplete history inventory",
    )
    require(
        returned == expected
        and editions["export"] == {"winter", "spring"}
        and editions["vtt"] == {str(i) for i in range(1, 13)},
        "incomplete research editions",
    )
    require(
        edges == dict(warc=24, cdx=24, cdxj=24, export=510, hls=145, vtt=0),
        "missing research relationships",
    )
    return dict(rows=counts, research_edges=edges, partition_readback=partitions)


def relocated_history(log, traced):
    plan = json.loads((FIXTURES / "resilience-relocation.json").read_bytes())
    inventory, originals, captures = {}, set(), set()
    totals = Counter()
    for row in rows(log):
        if "restored" not in row:
            continue
        kind = row["kind"]
        require(kind not in inventory and kind in plan["sources"], "unexpected history restore")
        expected = plan["sources"][kind]
        item = row["restored"]
        keys = item["originals"]
        records = item["captures"]
        require(
            all(item[key] == expected[key] for key in ("rows", "archives", "direct", "joins"))
            and item["raw_links"] == item["rows"] * len(plan["modes"])
            and item["pending"] == plan["pending_deliveries"]
            and item["rejected"] == item["joins"]
            and item["empty"] == (plan["empty_limited_hls_return"] if kind == "hls" else 0)
            and item["network_syscalls"] == (plan["offline_requests"] if traced else None)
            and item["records_sha256"].keys() == set(plan["modes"])
            and all(
                re.fullmatch("[0-9a-f]{64}", value)
                for value in [item["snapshot_sha256"], *item["records_sha256"].values()]
            )
            and len(keys) == len(set(keys)) == expected["digests"]
            and all(re.fullmatch("[0-9a-f]{64}", value) for value in keys + records),
            "incomplete or inconsistent offline replay",
        )
        if kind in {"warc", "cdx", "cdxj"}:
            require(
                len(records) == len(set(records)) == item["rows"]
                and (not captures or captures == set(records)),
                "historical captures disagree",
            )
            captures.update(records)
        else:
            require(not records, "unexpected archive captures")
        originals.update(keys)
        counts = {
            k: item[k]
            for k in (
                "rows",
                "raw_links",
                "archives",
                "direct",
                "joins",
                "rejected",
                "empty",
                "pending",
            )
        }
        inventory[kind] = dict(counts, digests=len(keys))
        totals.update(counts)
    occurrences = len(captures) + sum(
        counts["rows"] for kind, counts in inventory.items() if kind not in {"warc", "cdx", "cdxj"}
    )
    require(
        inventory.keys() == plan["sources"].keys()
        and len(originals) == plan["unique_original_sha256"]
        and totals["raw_links"] == plan["required_raw_links"]
        and totals["rows"] == plan["rows_per_mode"]
        and occurrences == plan["distinct_occurrences_per_mode"]
        and totals["archives"] == plan["sealed_journals"],
        "incomplete cross-mode relocation",
    )
    return dict(
        sources=inventory,
        original_digests=len(originals),
        distinct_occurrences_per_mode=occurrences,
        totals=totals,
        network_syscalls=0 if traced else None,
    )


def stress(path, seconds=300, mixed=False):
    *intervals, audit = rows(path)
    require(
        intervals
        and intervals[-1]["seconds"] >= seconds > 0
        and (intervals[-1]["research"] > 0 if mixed else intervals[-1]["missions"] >= 60000)
        and all(
            r["restarts"] == i
            and r["kills"] == (i + 1) // 2
            and r["peak_rss_kib"] <= LIMITS["max_rss_kib"]
            and r["max_fds"] <= LIMITS["max_fds"]
            and r["missions"] > (intervals[i - 1]["missions"] if i else 0)
            for i, r in enumerate(intervals)
        )
        and audit["database"] == "ok"
        and not audit["pending_deliveries"]
        and audit["checked_originals"] == intervals[-1]["missions"] * 2,
        "stress audit mismatch",
    )
    return dict(intervals[-1], originals=audit["checked_originals"], state_bytes=audit["bytes"])


def check_arrival_replay(plan, offer, row):
    if not offer.get("replay"):
        return
    proof = plan["replay_after_restart"]
    check = row["replay"]
    require(
        check["keys"] == row["verified"]
        and check["new_requests"] == proof["new_requests"]
        and check["retained"] == proof["retained_slots"]
        and check["seconds"] > 0,
        "mission replay changed the installation",
    )
    if not (step := offer.get("sample_seconds")):
        return
    volume = plan["equal_volume"]
    require(
        row["offered"] == volume["offers"]
        and all(0 < n <= volume["per_site"] for n in row["site_counts"].values()),
        "incomplete steady demand",
    )
    check_progress(plan, step, row)


def check_progress(plan, step, row):
    samples = row["samples"]
    require(
        row["peak_kib"] == max([row["kernel_peak_kib"], *(s["rss_kib"] for s in samples)])
        and len(samples) * step == row["seconds"],
        "incomplete sampling",
    )
    previous = (0, 0, 0)
    for i, sample in enumerate(samples):
        sent, accepted, settled = sample["submitted"], sample["admitted"], sample["settled"]
        require(
            i * step <= sample["elapsed"] < (i + 1) * step
            and previous[0] < sent <= row["offered"] - row["client_missed"]
            and previous[1] <= accepted <= min(row["verified"], sent)
            and previous[2] <= settled <= accepted <= settled + plan["retained_jobs"] + 1
            and 0 < sample["rss_kib"] <= row["peak_kib"]
            and 0 < sample["fds"] <= LIMITS["max_fds"],
            "inconsistent resource or progress sample",
        )
        previous = sent, accepted, settled


def check_demand(plan, offer, row):
    admitted = row["verified"]
    sites = row["site_counts"]
    refusals = row["refused"]
    peak = row["sampled_peak"]
    require(
        row["seconds"] == offer["seconds"]
        and row["offered"] == row["seconds"] * row["per_second"]
        and admitted > 0
        and admitted == sum(sites.values())
        and sites.keys() <= set(plan["synthetic_sites"])
        and row["records"] == admitted * len(plan["expected_per_admission"]["paths"])
        and refusals.keys() <= set(plan["admission"]["refusals"])
        and row["client_missed"] >= 0
        and all(n > 0 for n in refusals.values())
        and row["offered"] == admitted + row["client_missed"] + sum(refusals.values())
        and row["full_rate"] == (admitted == row["offered"])
        and 0 <= peak["retained"] <= plan["retained_jobs"]
        and 0 <= peak["queued"] <= LIMITS["max_queued"]
        and 0 <= peak["active"] <= LIMITS["max_active"]
        and 0 < row["peak_kib"] <= LIMITS["max_rss_kib"],
        "unaccounted demand or capacity overrun",
    )


def arrivals(path, previous, current, profile="short", pairs=1, *, readback=True):
    plan = json.loads((FIXTURES / "resilience-arrivals.json").read_bytes())
    offer = plan["offers"][profile]
    records = rows(path)
    expected = {
        (binary, rate, pair)
        for binary in (previous, current)
        for rate in offer["per_second"]
        for pair in range(1, pairs + 1)
    }
    for row in records:
        key = row["binary_sha256"], row["per_second"], row["pair"]
        require(key in expected and row["profile"] == profile, "unexpected offered load")
        expected.remove(key)
        check_demand(plan, offer, row)
        if readback:
            require(
                row["byte_matches"] == row["records"] and row["deliveries_per_edit"] == [],
                "mismatched fixed-rate originals",
            )
        check_arrival_replay(plan, offer, row)
    require(not expected, "missing offered-load trial")
    return records


def retained_usage(path, binary):
    plan = json.loads((FIXTURES / "resilience-health.json").read_bytes())
    row = single(path)
    samples = row["samples"]
    restart = row["restart"]
    final = row["updated"]
    require(
        row["binary_sha256"] == digest(binary)
        and [s["admissions"] for s in samples] == plan["sizes"]
        and samples[0]["bytes"] == 0
        and all(a["bytes"] < b["bytes"] for a, b in pairwise(samples))
        and restart["admissions"] == samples[-1]["admissions"]
        and restart["bytes"] == samples[-1]["bytes"] < final["bytes"]
        and final["admissions"] == row["replay"]["keys"] == plan["final_admissions"]
        and row["replay"]["new_requests"] == plan["repeated_requests"]
        and row["replay"]["retained"] == 0
        and row["records"] == row["byte_matches"] == plan["final_originals"],
        "retained usage disagrees after restart, release or replay",
    )
    for sample in [*samples, restart, final]:
        timings = sample["repeated_ms"]
        require(
            sample["first_ms"] > 0
            and sample["cpu_seconds"] >= 0
            and 0 < timings["median"] <= timings["p95"] <= timings["max"],
            "invalid health measurement",
        )
    return row


def contention(path, binary, scenario="short"):
    fixture = json.loads((FIXTURES / "resilience-contention.json").read_bytes())
    plan = json.loads((FIXTURES / fixture["workload"]).read_bytes())
    load = fixture[scenario]
    watch = fixture["watch"]
    period = fixture["period_seconds"]
    evidence = json.loads((FIXTURES / "resilience-arrival-evidence.json").read_bytes())
    minimum = evidence["changed"]["required_per_edit"]["bounded_minimum"]
    row = single(path)
    check_demand(plan, load, row)
    check_arrival_replay(plan, {"replay": fixture["replay_every_admitted_key"]}, row)
    check_progress(plan, period, row)
    require(
        row["binary_sha256"] == digest(binary)
        and re.fullmatch("[0-9a-f]{64}", row["settings"])
        and row["per_second"] == fixture["offered_per_second"]
        and row["offered"] == load["offers"]
        and row["standing"]
        == watch["initial_items"] + watch["extra_items_per_edit"] * load["edits"]
        and row["studies"] == load["research"]
        and row["raw_links"]
        == row["records"]
        == row["verified"] * fixture["private_deliveries_per_admission"]
        and row["pending_deliveries"] == fixture["max_pending_after_drain"]
        and row["replay"]["new_requests"] == fixture["replayed_requests"],
        "mixed pressure delivery or replay mismatch",
    )
    changed = row["deliveries_per_edit"]
    require(
        row["byte_matches"] == row["records"]
        and len(changed) == load["edits"]
        and all(n >= minimum for n in changed)
        and sum(changed) <= row["site_counts"][fixture["shared_recipe"]],
        "edited original missing or delivered to another site",
    )
    windows = row["period_counts"]
    require(
        len(windows) * period == load["seconds"]
        and len(row["site_counts"]) == fixture["required_sites_progressing"]
        and all(
            counts.keys() == row["site_counts"].keys()
            and all(0 < n <= period * row["per_second"] // len(counts) for n in counts.values())
            for counts in windows
        )
        and {k: sum(w[k] for w in windows) for k in row["site_counts"]} == row["site_counts"],
        "missing per-source deliveries during mixed pressure",
    )
    edits = row["observations"]
    require(
        len(edits) == load["edits"]
        and [e["settled_ms"] for e in edits] == sorted({e["settled_ms"] for e in edits})
        and all(
            edit["edition"] == i
            and 0 < edit["settled_ms"] < 1000 * load["seconds"]
            and 1 <= edit["polls"] <= LIMITS["max_watch_polls"]
            and 0 <= edit["due_lag_ms"] <= edit["delay_ms"]
            and edit["delay_ms"] <= 1000 * period * watch["max_scheduled_periods"]
            and 0 < edit["research_ms"] <= 1000 * watch["maximum_research_drain_seconds"]
            for i, edit in enumerate(edits, 1)
        ),
        "scheduled edit or research outside pressure limits",
    )
    return row


def scheduled(path, binary, scenario="short"):
    fixture = json.loads((FIXTURES / "resilience-scheduled.json").read_bytes())
    plan = fixture[scenario]
    *edits, audit = rows(path)
    count = plan.get("changes", fixture["watch"]["changes"])
    step = plan["restart_interval"]
    require(
        audit["binary_sha256"] == digest(binary)
        and audit["scenario"] == scenario
        and audit["live"] == count + fixture["watch"]["initial"]
        and audit["events"] == 2 * count
        and audit["studies"] == plan["studies"]
        and audit["missions"] == plan["triggered_deliveries"]
        and audit["jobs"] == audit["studies"] + audit["missions"]
        and audit["history"] == plan["rows"]
        and audit["raw_links"] == audit["live"] + audit["missions"] + audit["history"]
        and audit["blocked"] == plan["windows"]
        and len(edits) == count,
        "incomplete scheduled or triggered delivery",
    )
    require(
        [r["edition"] for r in edits if r["blocked"]] == list(range(1, count, step))
        and all(
            r["edition"] == i + 1
            and r["epoch"] == i // step
            and 1 <= r["polls"] <= fixture["watch"]["max_polls"]
            and 0 <= r["queued"] <= fixture["queued"]
            and 0 < r["peak_kib"] <= LIMITS["max_rss_kib"]
            and r["settlement_ms"] >= r["events_ms"] >= 0
            for i, r in enumerate(edits)
        ),
        "scheduled acquisition outside limits",
    )
    epochs = {r["epoch"]: r for r in edits}
    stats = {
        key: distribution([r[key] for r in edits])
        for key in ("lag_ms", "polls", "detection_ms", "settlement_ms", "events_ms")
    }
    require(
        audit.pop("lag")
        == dict(median_ms=stats["lag_ms"]["median"], p95_ms=stats["lag_ms"]["p95"]),
        "scheduled lag mismatch",
    )
    return dict(
        audit,
        **stats,
        starts=len(epochs),
        kills=len(epochs) // 2,
        peak_kib=max(r["peak_kib"] for r in edits),
        collector_cpu_seconds=round(sum(r["cpu"] for r in epochs.values()), 3),
        write_bytes=sum(r["write_bytes"] for r in epochs.values()),
        blocked_lag_ms=distribution([r["lag_ms"] for r in edits if r["blocked"]]),
        queue_after_settlement=max(r["queued"] for r in edits),
    )


def relocated_bursts(cycles, traced):
    plan = json.loads((FIXTURES / "resilience-burst-restore.json").read_bytes())
    seen = set()
    for burst, expected in zip(cycles, plan["relocations"], strict=True):
        proof = burst["relocated"]
        digest = proof["snapshot_sha256"]
        require(
            re.fullmatch("[0-9a-f]{64}", digest)
            and digest not in seen
            and proof["snapshot_bytes"] > 0
            and proof["counts"] == expected
            and proof["raw_links"] == expected["private_records"] + expected["watch_versions"]
            and proof["seconds"] > 0
            and proof["network_syscalls"] == (plan["network_calls_on_replay"] if traced else None),
            "incomplete offline verification of retired delegations",
        )
        seen.add(digest)


def coverage(work, run):
    cycles = rows(work / "research-bursts.jsonl")
    limits = json.loads((FIXTURES / "resilience-delegation.json").read_bytes())
    expected = limits["per_cycle"]
    require(
        [r["cycle"] for r in cycles] == list(range(1, limits["cycles"] + 1)),
        "missing capacity cycle",
    )
    if "native/tests/fixtures/resilience-burst-restore.json" in run["fixtures"]:
        relocated_bursts(cycles, bool(run["strace_sha256"]))
    for burst in cycles:
        burst.pop("binary")
        require(
            burst["waves"] == expected["new_keys"] == 20
            and burst["watch_versions"] == expected["watch_versions"] == 21
            and burst["provider_units"] == expected["units"] == 80
            and burst["private_records"] == expected["private_records"] == 40
            and burst["mission_slots_released"] == expected["released_mission_slots"] == 20
            and burst["research_slots_released"] == expected["released_research_slots"] == 20
            and burst["drain_seconds"] < 240,
            "incomplete capacity cycle",
        )
    turnover = rows(work / "turnover.jsonl")
    trial = turnover[-1]
    require(
        [r["retired"] for r in turnover[:-1]] == [4, 8]
        and trial["studies"] == trial["documents"] == trial["publishers"] == 8
        and trial["requests_per_publisher"] == trial["pairs"] == trial["hourly_peak"] == 2
        and trial["restarts"] == 1
        and trial["saturated_control"] == "deferred",
        "incomplete one-slot retention or pacing trial",
    )
    imports = work / "large-import.log"
    positions = [
        (r["first_line"], r["rows"]) for r in rows(imports) if "committed" in r and r["skipped"]
    ]
    require(
        positions == [(1, 4000), (4001, 4000), (8001, 4000)]
        and "matched uninterrupted delivery" in imports.read_text(),
        "incomplete import",
    )
    lag = {}
    for mode in ("independent", "same"):
        delays = re.findall(rf"Scheduled watch {mode} host lag ms ([\d.]+)", imports.read_text())
        require(len(delays) == 3, "missing scheduled watch trial")
        lag[mode] = distribution([float(x) for x in delays])
    return dict(
        history=history(work / "history-exhaustive.log"),
        research=cycles,
        retention=trial,
        pinned_rows=sum(n for _, n in positions),
        watch_lag_ms=lag,
    )


def confirmation(path, *, relocated):
    plan = json.loads((FIXTURES / "resilience-confirmation.json").read_bytes())
    trial, *holds = rows(path)
    expected = plan["expected"]
    offsets = expected["ranges_per_mode"]
    require(
        trial["previous"] is False
        and trial["extra_bytes"] == expected["additional_staged_data_bytes"]
        and trial["ranges"] == offsets[:1] + expected["permitted_retry_offsets"] + offsets[1:]
        and trial["units"] == expected["research_debits"]
        and trial["references"] == expected["observations"]
        and trial["objects"] == expected["published_objects"],
        "inconsistent observation of a published original",
    )
    extra = {}
    if relocated:
        relocation = json.loads((FIXTURES / "resilience-confirmation-restore.json").read_bytes())
        result = holds.pop(0)
        require(
            result
            == dict(
                trial,
                concurrent_ranges=relocation["additional_work"]["ranges"],
                restored=relocation["during_interruption"],
            ),
            "inconsistent confirmation after relocation",
        )
        extra["relocated"] = result
    require(
        [e["point"] for e in holds] == plan["holds"]
        and all(
            e["recovery"] == (offsets[-1:] if e["point"] == "missing_publication" else offsets)
            and e["reason"]
            == {
                "missing_publication": "artifact_storage_conflict",
                "replaced_validator": "artifact_version_changed",
            }.get(e["point"], "artifact_digest_mismatch")
            for e in holds
        ),
        "missing range confirmation refusals",
    )
    return dict(transfer=trial, refusals=holds, **extra)


def inode_pressure(path):
    plan = json.loads((FIXTURES / "resilience-inodes.json").read_bytes())
    watch = plan["watch"]
    reading = single(path)
    require(
        0 < reading["delivery_free_bytes"] <= plan["delivery"]["volume_bytes"]
        and 0 < reading["backup_free_bytes"] <= plan["backup"]["volume_bytes"]
        and reading["watch"] == watch["deliveries"]
        and reading["versions"] == watch["versions"]
        and reading["replay_candidates"] == watch["source_requests_after_kill"]
        and reading["independent"] == plan["independent"]["deliveries"]
        and reading["pending"] == plan["pending_after_recovery"]
        and reading["raw_links"] == plan["verified_raw_links"]
        and reading["failed_publications"] == plan["failed_publications"]
        and reading["verified"] == plan["verified_snapshots"],
        "incomplete recovery after inode exhaustion",
    )
    return reading


def pressure_cuts(path):
    spec = json.loads((FIXTURES / "resilience-pressure.json").read_bytes())
    cases = [f"{edge}-{event}" for event in spec["events"] for edge in spec["edges"]]
    expected = spec["expected"]
    data = rows(path)
    proof = [r["exhausted_and_recovered"] for r in data if "exhausted_and_recovered" in r]
    require(
        len(proof) == expected["recovered"] == expected["cuts"] and proof == cases,
        "incomplete SIGKILL under ENOSPC",
    )
    metered = around("debit", "return", "release")
    debits = [r for r in data if r.get("point") in metered]
    units = dict.fromkeys(sorted(metered), expected["units_per_other_delegation"])
    units["after-debit"] = expected["units_after_debit_reconciliation"]
    require(
        len(debits) == len(metered)
        and {r["point"]: r["units"] for r in debits} == units
        and all(r["records"] == expected["distinct_mission_records"] for r in debits),
        "incorrect pressure recovery charges",
    )
    return dict(points=proof, volume_bytes=spec["volume_bytes"], units=units)


def transfer(upgrade, binary):
    film = json.loads((FIXTURES / "resilience.json").read_bytes())["film"]
    offsets = film["offsets"]
    require(
        upgrade["stale_refused"]
        and not upgrade["rollback_replay_requests"]
        and upgrade["legacy_offset"] == offsets[1]
        and upgrade["offsets"]
        == offsets[:1] + film["retry_after_interruption"] + offsets[1:] + offsets
        and upgrade["delivered"] == 2 * film["deliveries_per_mode"]
        and upgrade["originals"] == film["objects"],
        "rollback or resumed range verification failed",
    )
    [local] = [run for run in upgrade["relocation"] if not run["emulated"]]
    require(
        local["checked_archives"] == 1
        and local["checked_batches"] == local["references"] == 2
        and local["substitution_refused"]
        and local["binary_sha256"] == digest(binary),
        "relocated evidence or executable mismatch",
    )


def recovery(work):
    cases = {}
    for name, expected in FAULTS.items():
        points = [r["point"] for r in rows(work / (name + ".log"))]
        require(
            len(points) == len(expected) and set(points) == expected,
            f"missing or repeated {name} checks",
        )
        cases[name] = sorted(points)
    pressure = rows(work / "evidence-pressure.log")
    require(
        len(pressure) == 3
        and {r["edge"] for r in pressure} == {"raw", "batch", "wal"}
        and all(
            r["pending"] == 1
            and r["delivered"] == (2 if r["edge"] == "wal" else 1)
            and r.get("duplicates", 0) == r.get("acquired_again", 0) == 0
            for r in pressure
        ),
        "incomplete pressure trials",
    )
    trials = rows(work / "recovery.log")
    require(
        len(trials) == 2
        and all(
            r["checked_raw_links"] == 4004
            and r["checked_research_archives"] == 1
            and not r["pending_deliveries"]
            and r["private_objects"] == 1
            and r["original_references"] == 2
            for r in trials
        ),
        "missing recovery verification",
    )
    keys = (
        "checked_raw_links",
        "checked_research_archives",
        "checked_batches",
        "original_references",
        "private_objects",
        "checked_originals",
        "bytes",
        "files",
    )
    turnover = rows(work / "triggers.log")
    require(
        turnover
        == [
            dict(pending_protected=True, delivered=1, retry_requests=0),
            dict(upgraded=False, trigger_events=6, jobs=4, archives=2),
            dict(upgraded=True, trigger_events=6, jobs=4, archives=2),
        ],
        "trigger turnover or delivery protection failed",
    )
    receipt_commits, compaction = verify_compaction(work / "compaction.log")
    receiver = single(work / "receiver.log")
    disclosure = single(work / "disclosure.log")
    damaged = single(work / "integrity.log")
    upgrade = single(work / "rollover.log")
    require(
        receiver["puts"] == receiver["attempts"] == receiver["acknowledged"] == 1,
        "receiver settlement mismatch",
    )
    require(
        disclosure["projected_cells"] == 1
        and not disclosure["replay_requests"]
        and not disclosure["after_revocation_requests"],
        "disclosure mismatch",
    )
    require(
        damaged["rejected"] == 22
        and damaged["sealed"] == damaged["recovered"] == 2
        and damaged["pending"] == damaged["restored_pending"] == 1
        and damaged["raw_links"] == 4,
        "missing corruption or pending restore controls",
    )
    return dict(
        points=cases,
        trigger_turnover=turnover,
        compaction=compaction,
        receipt_commits=receipt_commits,
        pressure=pressure,
        pressure_cuts=pressure_cuts(work / "pressure-cuts.log"),
        backups=[{k: r[k] for k in keys} for r in trials],
        receiver=receiver,
        disclosure=disclosure,
        damaged=damaged,
        upgrade=upgrade,
    )


def service_rates(data, current):
    by_profile = defaultdict(list)
    for row in data:
        variant = "candidate" if Path(row["binary"]) == current else "previous"
        key = (row["concurrency"], variant, row["limits"], row["monitor"])
        by_profile[key].append(row)
    profiles = []
    for (width, variant, limits, monitor), samples in sorted(by_profile.items()):

        def median(field, samples=samples):
            return round(statistics.median(r[field] for r in samples), 4)

        profiles.append(
            dict(
                width=width,
                build=variant,
                limits=limits,
                monitoring=monitor,
                runs=len(samples),
                jobs_per_run=samples[0]["missions"],
                **{
                    k: median(k)
                    for k in (
                        "ready_ms",
                        "idle_cpu_seconds",
                        "items_per_second",
                        "cpu_seconds",
                        "peak_rss_kib",
                        "write_bytes",
                        "write_chars",
                        "state_bytes",
                    )
                },
                median_p95_ms={
                    k: statistics.median(s[k]["p95_ms"] for s in samples)
                    for k in ("queue", "processing", "completion")
                },
            )
        )
    return profiles


def timings(work, binary):
    groups = defaultdict(list)
    for sample in rows(work / "restart.log"):
        if "binary" in sample:
            current = Path(sample["binary"]) == binary
            require(
                sample["rows"] == 4000
                and sample["committed"] >= 3008
                and sample["skipped"] == (sample["committed"] if current else 0),
                "invalid restart boundary",
            )
            groups["candidate" if current else "previous"].append(sample)
    require(
        len(groups) == 2 and all(len(samples) == 5 for samples in groups.values()),
        "incomplete recovery timings",
    )
    profiles = service_rates(rows(work / "throughput.jsonl"), binary)
    require(
        len(profiles) == 8 and all(p["runs"] == 7 for p in profiles), "incomplete replay series"
    )
    latency = rows(work / "latency.jsonl")
    require(
        [r["case"] for r in latency] == list(CASES)
        and all(
            len(r["samples"]) == 2 and all(len(samples) == 21 for samples in r["samples"])
            for r in latency
        ),
        "incomplete latency series",
    )
    return dict(
        restart_seconds={
            k: distribution([s["restart_seconds"] for s in samples])
            for k, samples in groups.items()
        },
        audit=single(work / "audit.log"),
        service=profiles,
        latency_ms={
            r["case"]: dict(
                previous=distribution(r["samples"][0]), candidate=distribution(r["samples"][1])
            )
            for r in latency
        },
    )


def summarize(work, sustained, physical):
    run = json.loads((work / "inputs.json").read_bytes())
    revision = (work / "commit").read_text().strip()
    require(
        run["revision"] == revision
        and re.fullmatch("[0-9a-f]{40}", revision)
        and (work / "result").read_text().strip()
        == f"All local checks passed for {revision} on {(work / 'platform').read_text().strip()}",
        "missing completion or mismatched revision",
    )
    package = digest(work / "one.tar.gz")
    require(package == digest(work / "two.tar.gz"), "package mismatch")
    binary = work / "one/bin/ghimera-native"
    require(digest(binary) == digest(work / "two/bin/ghimera-native"), "staged binary mismatch")
    require(
        all(digest(ROOT / p) == expected for p, expected in run["fixtures"].items()),
        "qualification inputs changed",
    )
    short = report(work / "mixed.jsonl", binary)
    require(
        short["run"]["revision"] == revision
        and short["status"] == "completed"
        and short["fault_cycles"]
        and short["settled"]["kills"],
        "incomplete mixed run",
    )
    installed = {name: single(work / (name + ".log")) for name in ("fresh", "storage", "upgrade")}
    require(
        all(v["native_only"] and v["restored"] for v in installed.values())
        and installed["upgrade"]["previous_build"],
        "installation rehearsal failed",
    )
    pressure = [
        "temporary preview short write recovered",
        "temporary_storage_pressure recovered",
        "storage_pressure recovered",
        "temporary_inode_pressure recovered",
        "inode_pressure recovered",
        "full snapshot volume left no partial copy",
    ]
    results = (work / "storage.log").read_text().splitlines()
    require(all(results.count(case) == 1 for case in pressure), "incomplete storage controls")
    installed["storage"]["controls"] = pressure
    scratch = work / "scratch.log"
    require(
        passed(scratch) == 1 and "Retained test scratch entries: 0" in scratch.read_text(),
        "test scratch leak",
    )
    controls = single(work / "log-controls.log")
    require(
        controls["rejected"] >= 20 and controls["partial_passed"] is False,
        "continuous run controls missing",
    )
    recovery_checks = recovery(work)
    if "native/tests/fixtures/resilience-confirmation.json" in run["fixtures"]:
        recovery_checks["confirmation"] = confirmation(
            work / "confirmation.log",
            relocated="native/tests/fixtures/resilience-confirmation-restore.json"
            in run["fixtures"],
        )
    if "native/tests/fixtures/resilience-inodes.json" in run["fixtures"]:
        recovery_checks["inode_pressure"] = inode_pressure(work / "inode-pressure.log")
    transfer(recovery_checks["upgrade"], binary)
    builds = {name: build_info(work / name) for name in ("core", "san")}
    require(
        builds["core"]["build"] == "Release" and builds["san"]["options"]["SANITIZE"] == "ON",
        "expected a release package and instrumented tests",
    )
    if run["clang_checks"]:
        builds["tsan"] = build_info(work / "tsan")
    logs = {
        path.name: digest(path)
        for path in sorted(work.iterdir())
        if path.is_file() and path.suffix in (".log", ".jsonl") and path.name != "sustained.jsonl"
    }
    evidence_checks = coverage(work, run)
    if "native/tests/fixtures/archive.json" in run["fixtures"]:
        evidence_checks["qualification_rehearsal"] = rehearsal(work, binary)
    portable = "native/tests/fixtures/portable.json" in run["fixtures"]
    if portable:
        expanded = "native/tests/fixtures/archive.json" in run["fixtures"]
        require(
            controls["portable_rejected"] >= (22 if expanded else 17),
            "missing portable report controls",
        )
        handoff = qualification_portable.qualify(work, binary, expanded=expanded)
        installed_previous = run.get("installed_previous_sha256")
        require(
            handoff["image"]["previous_sha256"]
            == (installed_previous or run["previous_sha256"]["ghimera-native"]),
            "unexpected prior portable executable",
        )
        if installed_previous:
            checkpoint = single(work / "portable-transfer.log")
            require(
                checkpoint["previous_sha256"] == installed_previous
                and re.fullmatch("[0-9a-f]{64}", checkpoint["verified_prefix"]),
                "unverified previous installation checkpoint",
            )
            transfer(checkpoint, binary)
            handoff["verified_transfer"] = checkpoint
        evidence_checks["portable"] = handoff
    if "native/tests/fixtures/resilience-relocation.json" in run["fixtures"]:
        evidence_checks["relocated_history"] = relocated_history(
            work / "history-exhaustive.log", bool(run["strace_sha256"])
        )
    if "native/tests/fixtures/resilience-contention.json" in run["fixtures"]:
        require(controls["pressure_rejected"] >= 15, "missing pressure log controls")
        evidence_checks["mixed_pressure"] = contention(work / "contention.jsonl", binary)
    if "native/tests/fixtures/resilience-health.json" in run["fixtures"]:
        evidence_checks["retained_usage"] = retained_usage(work / "health.jsonl", binary)
    return dict(
        schema="ghimera.qualification/1",
        run=run,
        builds=builds,
        log_controls=controls,
        package_sha256=package,
        binary_sha256=digest(binary),
        tests=suites(work, run["clang_checks"], portable),
        installation=installed,
        coverage=evidence_checks,
        scheduled=scheduled(work / "scheduled.jsonl", binary),
        arrivals=arrivals(
            work / "arrivals.jsonl",
            run["previous_sha256"]["ghimera-native"],
            digest(binary),
            readback="native/tests/fixtures/resilience-arrival-evidence.json" in run["fixtures"],
        ),
        recovery=recovery_checks,
        performance=timings(work, binary),
        burst=stress(work / "burst.jsonl"),
        accelerated_mixed=stress(work / "endurance.jsonl", run["endurance_seconds"], mixed=True),
        mixed=short,
        physical_run=report(sustained, binary, physical) if sustained else None,
        log_sha256=logs,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("--record-inputs", type=Path, metavar="PREVIOUS_BUILD")
    parser.add_argument("--sustained", type=Path, help="single continuous hardware log")
    parser.add_argument("--physical", action="store_true", help="attest physical hardware")
    parser.add_argument("--require-24h", action="store_true")
    args = parser.parse_args()
    if (args.physical or args.require_24h) and not args.sustained:
        parser.error("provide --sustained with the original continuous workload log")
    if args.record_inputs:
        result = inputs(args.record_inputs)
    else:
        try:
            result = summarize(args.work.resolve(), args.sustained, args.physical)
            if args.sustained:
                original = json.loads((args.work / "summary.json").read_bytes())
                require(
                    original == dict(result, physical_run=None), "previous software results changed"
                )
        except (OSError, IndexError, KeyError, TypeError, ValueError) as error:
            parser.error(
                str(error) if type(error) is ValueError else "missing or invalid local report"
            )
    print(json.dumps(result, indent=2, sort_keys=True, allow_nan=False))
    if args.require_24h and not (result.get("physical_run") or {}).get("physical_24h_passed"):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
