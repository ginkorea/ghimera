"""Combine true ENOSPC and SIGKILL at both sides of every durable operation."""

import json
import os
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


def main():
    root = Path("/trials")
    info = os.statvfs(root)
    assert Path(tempfile.gettempdir()) == root and root.is_mount() and PROOF.is_mount()
    assert root.stat().st_dev != PROOF.stat().st_dev and not list(PROOF.iterdir())
    assert info.f_blocks * info.f_frsize == SPEC["volume_bytes"]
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
