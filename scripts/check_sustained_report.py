"""Apply negative controls to a real, completed short run of the mixed workload."""

import argparse
import json
import sys
import tempfile
from copy import deepcopy
from pathlib import Path

from sustained_report import report


def check_contention(log, binary):
    from qualification_report import contention

    original = contention(log, binary)
    cases = [
        (("client_missed",), original["client_missed"] + 1),
        (("replay", "new_requests"), 1),
        (("replay", "keys"), original["verified"] - 1),
        (("sampled_peak", "queued"), 13),
        (("samples", 1, "admitted"), -1),
        (("byte_matches",), original["records"] - 1),
        (("deliveries_per_edit", 0), 0),
        (("raw_links",), original["raw_links"] - 1),
        (("pending_deliveries",), 1),
        (("standing",), original["standing"] - 1),
        (("studies",), original["studies"] - 1),
        (("period_counts", 1, "one"), 0),
        (("observations", 0, "polls"), 4),
        (("observations", 1, "research_ms"), 60001),
        (("observations", 1, "settled_ms"), 1000 * original["seconds"]),
    ]
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "trial"
        for keys, replacement in cases:
            changed = deepcopy(original)
            target = changed
            for key in keys[:-1]:
                target = target[key]
            target[keys[-1]] = replacement
            path.write_text(json.dumps(changed))
            try:
                contention(path, binary)
            except ValueError:
                continue
            raise AssertionError(f"accepted a damaged pressure log at {keys}")
    return len(cases)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--contention", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires assertions")
    ok = report(args.log, args.binary, True)
    assert ok["status"] == "completed" and not ok["physical_24h_passed"]
    assert ok["fault_cycles"] and ok["edits"] >= 2 and ok["settled"]["kills"] >= 1
    original = [json.loads(line) for line in args.log.read_text().splitlines()]
    sample = next(i for i, r in enumerate(original) if r["event"] == "sample")
    faults = next(i for i, r in enumerate(original) if r["event"] == "faults")
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "trial"

        def publish(events):
            path.write_text("".join(json.dumps(e) + "\n" for e in events))

        def refused(binary=args.binary):
            try:
                report(path, binary, True)
            except ValueError:
                return
            raise AssertionError("damaged log accepted")

        publish(original[:-1])
        assert report(path, args.binary, True)["status"] == "incomplete"
        refused(Path(sys.executable))
        path.write_bytes(path.read_bytes()[:-1])
        refused()
        publish(original + original)
        refused()
        publish(original[:sample] + original[sample + 1 :])
        refused()
        publish(original[:faults] + original[faults + 1 :])
        refused()
        mutations = [
            (0, "seconds", 86400),
            (0, "inventory", "0" * 64),
            (0, "inputs", {}),
            (0, "restart_seconds", 0),
            (sample, "polls", 4),
            (sample, "elapsed", 86400),
            (sample, "max_fds", 129),
            (sample, "queue_peak", 13),
            (sample, "rss_kib", 262145),
            (faults, "checks", []),
            (-1, "seconds", 86400),
            (-1, "audit", "damaged"),
            (-1, "edits", 0),
            (-1, "verified_mission_records", 0),
            (-1, "verified_archives", 0),
        ]
        for i, key, replacement in mutations:
            changed = deepcopy(original)
            changed[i][key] = replacement
            publish(changed)
            refused()
    controls = dict(rejected=5 + len(mutations), partial_passed=False)
    if args.contention:
        controls["pressure_rejected"] = check_contention(args.contention, args.binary)
    print(json.dumps(controls))


if __name__ == "__main__":
    main()
