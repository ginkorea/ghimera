"""Combine true ENOSPC and SIGKILL at both sides of every durable operation."""

import json
import os
import sys
import tempfile
from pathlib import Path

import control_capacity
import control_compaction
import control_resilience
import control_transfers
import control_versions

CLI = "/stage/bin/ghimera-native"
FAULT = "/injected"
PROOF = Path("/pressure-proof")
SPEC = json.loads((Path(__file__).parent / "fixtures/resilience-pressure.json").read_bytes())


def check(point):
    event = point.split("-", 1)[1]
    if event == "reclaim":
        control_resilience.reclaim(CLI, FAULT, point)
    elif event in {"admit", "enqueue", "deliver", "ack", "receipt"}:
        control_resilience.acquisition(CLI, FAULT, point)
    elif event in {"debit", "return", "release"}:
        control_resilience.delegated(CLI, FAULT, point)
    elif event in {"append", "flush", "checkpoint", "original"}:
        control_transfers.trial(CLI, FAULT, point)
    elif event == "import":
        control_versions.block(CLI, FAULT, point.replace("-import", "_commit"))
    elif event == "retire":
        control_capacity.retire(CLI, FAULT, point)
    elif event == "archive":
        control_capacity.archive(CLI, FAULT, point)
    elif event == "compact":
        control_compaction.trial(CLI, FAULT, "/previous", point)
    else:
        raise ValueError(event)


def publication():
    import control_repack
    import portable_compaction
    import portable_retention
    import portable_upgrade

    spec = json.loads((Path(__file__).parent / "fixtures/portable-pressure.json").read_bytes())
    events = spec["events"]
    assert events["upgrade"] == list(portable_upgrade.CUTS)
    assert events["retention"] == list(portable_retention.CUTS)
    assert events["repack"] == list(control_repack.EVENTS)
    assert events["database"] == list(portable_compaction.CUTS)
    control_repack.trial(CLI, FAULT, "/previous")
    expected = set()
    for group, cuts in events.items():
        for event in cuts:
            for edge in SPEC["edges"]:
                point = f"{edge}-{event}"
                if group in {"upgrade", "staging"}:
                    portable_upgrade.migration(CLI, "/previous", FAULT, point)
                elif group == "retention":
                    portable_retention.trial(CLI, FAULT, point)
                elif group == "database":
                    portable_compaction.trial(
                        CLI, "incremental" if event == "incremental" else "full", FAULT, point
                    )
                else:
                    assert group == "repack"
                assert (PROOF / point).is_dir() and point not in expected
                expected.add(point)
                print(json.dumps(dict(exhausted_and_recovered=point)), flush=True)
    assert {p.name for p in PROOF.iterdir()} == expected
    assert len(expected) == spec["expected"]["recovered"]


def processing():
    import portable_outbox
    import portable_processing

    spec = portable_processing.TRIAL
    expected = set()
    for event in spec["events"]:
        for edge in spec["edges"]:
            point = f"{edge}-{event}"
            if event == "handoff":
                portable_processing.handoff(CLI, FAULT, point)
            elif event == "local-fallback":
                control_resilience.acquisition(CLI, FAULT, point)
            else:
                assert event == "unpack"
                portable_outbox.exercise(CLI, "/previous", FAULT, point)
                # Preparing the old delivery also makes a genuine ENOSPC cut.
                setup = "after-deliver-for-" + point
                (PROOF / "after-deliver").rename(PROOF / setup)
                expected.add(setup)
            assert (PROOF / point).is_dir() and point not in expected
            expected.add(point)
            print(json.dumps(dict(exhausted_and_recovered=point)), flush=True)
    assert {p.name for p in PROOF.iterdir()} == expected
    assert len(expected) == spec["expected"]["recovered"] + len(spec["edges"])


def projections():
    import portable_retention

    events = json.loads((Path(__file__).parent / "fixtures/portable-pressure.json").read_bytes())
    expected = set()
    for event in events["events"]["retention"]:
        for edge in SPEC["edges"]:
            key = f"{edge}-{event}"
            portable_retention.grouped(CLI, FAULT, key)
            assert (PROOF / key).is_dir() and key not in expected
            expected.add(key)
            print(json.dumps(dict(exhausted_and_recovered=key)), flush=True)
    assert {p.name for p in PROOF.iterdir()} == expected


def archives():
    import portable_archive

    portable_archive.watches.BINARY = CLI
    plan = portable_archive.PLAN
    expected = set()
    for operation in plan["operations"]:
        for name in plan["points"]:
            for edge in plan["edges"]:
                point = f"{edge}-{name}"
                portable_archive.trial(FAULT, operation, point)
                key = f"{edge}-{operation}-{name}"
                assert key not in expected
                (PROOF / point).rename(PROOF / key)
                expected.add(key)
                print(json.dumps(dict(exhausted_and_recovered=key)), flush=True)
    assert {p.name for p in PROOF.iterdir()} == expected
    assert len(expected) == plan["expected"]["recovered"]


def main():
    root = Path("/trials")
    info = os.statvfs(root)
    assert Path(tempfile.gettempdir()) == root and root.is_mount() and PROOF.is_mount()
    assert root.stat().st_dev != PROOF.stat().st_dev and not list(PROOF.iterdir())
    assert info.f_blocks * info.f_frsize == SPEC["volume_bytes"]
    modes = {"--archive": archives, "--processing": processing, "--projections": projections}
    if len(sys.argv) == 2 and sys.argv[1] in modes:
        modes[sys.argv[1]]()
        assert not list(root.iterdir()), "unexpected retained test files"
        return
    if sys.argv[1:] == ["--recovery"]:
        import portable_recovery

        portable_recovery.watches.BINARY = CLI
        expected = set()
        for edge, point in portable_recovery.interruptions():
            portable_recovery.transfer(FAULT, point, edge)
            key = portable_recovery.cut_point(edge, point)
            assert (PROOF / key).is_dir() and key not in expected
            expected.add(key)
            print(json.dumps(dict(exhausted_and_recovered=key)), flush=True)
        assert {p.name for p in PROOF.iterdir()} == expected
        assert not list(root.iterdir()), "unexpected retained test files"
        return
    if sys.argv[1:] == ["--publication"]:
        publication()
        assert not list(root.iterdir()), "unexpected retained test files"
        return
    assert not sys.argv[1:]
    control_resilience.verified_backup(CLI, FAULT)
    expected = set()
    for event in SPEC["events"]:
        for edge in SPEC["edges"]:
            point = f"{edge}-{event}"
            if event not in {"write", "sync", "publish"}:
                check(point)
            assert (PROOF / point).is_dir() and point not in expected
            expected.add(point)
            print(json.dumps(dict(exhausted_and_recovered=point)), flush=True)
    assert {p.name for p in PROOF.iterdir()} == expected
    assert len(expected) == SPEC["expected"]["recovered"]
    assert not list(root.iterdir()), "unexpected retained test files"


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("enable assertions")
    main()
