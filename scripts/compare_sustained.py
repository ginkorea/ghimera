"""Recheck both four-hour logs against the same frozen checkout and independent readbacks."""

import argparse
import json
import subprocess
from itertools import pairwise
from pathlib import Path

from sustained_report import ROOT, digest, distribution, report, require
from verify_sustained_inventory import expected, sha

PLAN = json.loads((ROOT / "native/tests/fixtures/portable.json").read_bytes())["baseline"]


def ratio(numerator, denominator):
    return numerator / denominator if denominator else None


def efficiency(versions, seconds, writes):
    metrics = {}
    for counter, count in writes.items():
        daily = count * 6 if count is not None else None
        target = PLAN["daily_targets_bytes"][counter]
        stretch = PLAN["stretch_bytes"][counter]
        metrics[counter] = dict(
            measured_bytes=count,
            daily_projection_bytes=daily,
            daily_target_bytes=target,
            daily_stretch_bytes=stretch,
            target_met=daily <= target if daily is not None else None,
            stretch_met=daily <= stretch if daily is not None else None,
            versions_per_decimal_gb=ratio(versions * 10**9, count),
        )
    return dict(
        versions=versions,
        elapsed_seconds=seconds,
        versions_per_hour=ratio(versions * 3600, seconds),
        writes=metrics,
    )


def check_inventory(inventory, edits, waves):
    versions = expected(edits)
    watch = {key for key in versions if key[0].startswith("https://one.test/")}
    missions = versions - {key for key in expected(0) if key[0] == "https://one.test/plain"}

    def counts(records, keys):
        return dict(
            records=records,
            versions=len(keys),
            urls=len({url for url, _ in keys}),
            digests=len({body for _, body in keys}),
        )

    require(
        inventory
        == dict(
            edits=edits,
            waves=waves,
            watch=counts(len(watch), watch),
            missions=counts(waves * 12, missions),
            total=counts(waves * 12 + len(watch), versions),
            sha256=sha(json.dumps(sorted(versions)).encode()),
        ),
        "independent evidence readback does not match the frozen editions",
    )


def resources(root, measured):
    data = json.loads((root / "resources").read_bytes())
    trace = root / "trace"
    with trace.open() as source:
        header = json.loads(next(source))
        samples = [json.loads(line) for line in source]
    require(
        data["schema"] == "ghimera.mixed-resources/1"
        and data["log_sha256"] == measured["log_sha256"]
        and data["binary_sha256"] == header["binary_sha256"] == measured["run"]["binary_sha256"]
        and data["interval"] == header["interval"] == 1
        and header["storage_interval"] == 1800
        and data["logical_cpus"] == len(header["affinity"])
        and data["samples"] == len(samples)
        and samples
        and 0 <= samples[0]["seconds"] <= 2
        and all(a["seconds"] < b["seconds"] for a, b in pairwise(samples))
        and samples[-1]["seconds"] >= PLAN["seconds"] - 1
        and data["fault_cycles"] == measured["fault_cycles"]
        and data["storage"]
        and data["storage"] == [s["storage"] for s in samples if "storage" in s]
        and data["unreadable"] == sum(s["unreadable"] for s in samples),
        "missing or inconsistent resource trace",
    )
    for field in ("rss_kib", "pss_kib", "fds", "processes"):
        key = field if field == "processes" else "aggregate_" + field
        require(
            data[key] == distribution([s[field] for s in samples]), "trace mismatch for " + field
        )
    return dict(**data, affinity=header["affinity"], trace_sha256=digest(trace))


def window(checkout, directory, binary):
    measured = report(directory / "log", binary, fixture_root=checkout)
    require(measured == json.loads((directory / "report").read_bytes()), "report mismatch")
    run = measured["run"]
    require(
        measured["status"] == "completed"
        and measured["edits"] >= PLAN["min_edits"]
        and run["seconds"] == PLAN["seconds"] <= measured["elapsed_seconds"]
        and run["restart_seconds"] == PLAN["restart_seconds"]
        and run["with_faults"]
        and run["revision"].startswith(PLAN["revision"])
        and run["inventory"] == PLAN["inventory_sha256"],
        "incomplete or incompatible four-hour trial",
    )
    observation = measured["observations"]
    require(
        observation["polls"]["max"] <= PLAN["max_polls"]
        and observation["due_lag_ms"]["p95"] <= PLAN["p95_due_lag_ms"],
        "watch missed the frozen freshness limit",
    )
    inv = json.loads((directory / "inventory").read_bytes())
    check_inventory(inv, measured["edits"], measured["waves"])
    service = measured["service"]
    return dict(
        report=measured,
        inventory=inv,
        resources=resources(directory, measured),
        efficiency=efficiency(
            inv["total"]["versions"],
            measured["elapsed_seconds"],
            {"wchar": service["write_chars"], "write_bytes": service["write_bytes"]},
        ),
    )


def compare(before, after):
    a, b = before["report"], after["report"]
    require(a["run"]["binary_sha256"] == PLAN["binary_sha256"], "wrong baseline")
    require(a["run"]["binary_sha256"] != b["run"]["binary_sha256"], "same binary twice")
    require(before["inventory"] == after["inventory"], "completed work differs")
    require(before["resources"]["affinity"] == after["resources"]["affinity"], "CPU set changed")
    # Settings include the absolute per-run scratch directories. The pinned harness
    # creates them under independent roots. Keep both original digests in the report.
    for field in ("hardware", "fault_cycles", "starts", "waves", "edits"):
        require(a[field] == b[field], "unequal " + field)
    require(a["settled"]["kills"] == b["settled"]["kills"], "unequal interruptions")
    reduction = {}
    for counter, old in before["efficiency"]["writes"].items():
        new = after["efficiency"]["writes"][counter]
        initial, final = old["measured_bytes"], new["measured_bytes"]
        reduction[counter] = (
            ratio(initial - final, initial) if final is not None and initial else None
        )
    return dict(
        schema="ghimera.sustained-pair/1",
        baseline=before,
        candidate=after,
        write_reduction_fraction=reduction,
    )


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("checkout", type=Path, help="unchanged Milestone 12 checkout")
    for role in ("baseline", "candidate"):
        cli.add_argument(
            role, type=Path, help="directory with log, trace, inventory, report and resources"
        )
        cli.add_argument(role + "_binary", type=Path)
    args = cli.parse_args()
    files = ["scripts", "native/tests"]
    subprocess.run(
        [
            "git",
            "-C",
            args.checkout,
            "diff",
            "--exit-code",
            "--quiet",
            PLAN["revision"],
            "--",
            *files,
        ],
        check=True,
    )
    old = window(args.checkout, args.baseline, args.baseline_binary)
    new = window(args.checkout, args.candidate, args.candidate_binary)
    print(json.dumps(compare(old, new), allow_nan=False, indent=2))


if __name__ == "__main__":
    main()
