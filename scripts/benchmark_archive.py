"""Compare a private packed backup against the exact audited directory snapshot."""

import argparse
import os
from pathlib import Path

from benchmark_retained import output
from sustained_report import digest
from trial_cost import storage, timed


def measure(binary, source, work, number, tree, restore):
    costs = {}

    def run(step, *args):
        result, costs[step] = timed(binary, *args)
        assert result["sha256"] == tree
        return result

    snapshot = work / f"archive-{number}"
    report = run("archive", "archive", source, snapshot, "--apply")
    assert report["applied"]
    proof = report["archive"]
    stream = digest(snapshot / "snapshot.gz")
    assert stream == proof["sha256"]
    stored = storage(snapshot)
    assert stored["files"] == 1 and stored["logical"] == proof["bytes"]
    assert stored["logical"] <= report["estimated_workspace_bytes"]
    verified = run("verify", "verify", snapshot, tree, "--archive", stream)
    assert verified["archive"]["sha256"] == stream
    assert (verified["files"], verified["bytes"]) == (report["files"], report["bytes"])
    if restore:
        fresh = work / "independent"
        args = ("restore", snapshot, fresh, tree, "--archive", stream, "--current", source)
        plan = run("reconcile", *args)
        assert plan["current_matches"]
        result = run("restore", *args, "--reconciled", plan["review_digest"], "--apply")
        assert result["applied"] and result["archive_verification"] == "expanded_and_audited"
        audit = run("independent", "audit", fresh)
        for field in (
            "files",
            "bytes",
            "checked_batches",
            "checked_research_archives",
            "checked_raw_links",
        ):
            assert audit[field] == report[field]
    output(sample=number, tree=tree, sha256=stream, storage=stored, metrics=costs)
    return stream


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("source", type=Path, help="quiescent synthetic bundle")
    parser.add_argument(
        "snapshot", type=Path, help="existing independently verified directory snapshot"
    )
    parser.add_argument("work", type=Path, help="a new private working directory")
    parser.add_argument("tree", help="trusted tree SHA-256 from the directory backup")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--restore", action="store_true")
    args = parser.parse_args()
    if not __debug__ or args.repeats < 1:
        parser.error("enable assertions and supply a positive sample count")
    binary, source, work = args.binary.resolve(), args.source.resolve(), args.work.resolve()
    assert not work.is_relative_to(source) and not work.is_relative_to(args.snapshot.resolve())
    work.mkdir(mode=0o700)
    os.umask(0o077)
    baseline, read = timed(binary, "verify", args.snapshot, args.tree)
    assert baseline["sha256"] == args.tree
    output(
        binary=digest(binary),
        tree=args.tree,
        source=storage(source),
        directory=storage(args.snapshot),
        verify=read,
    )
    samples = {
        measure(binary, source, work, i, args.tree, args.restore and i == args.repeats)
        for i in range(1, args.repeats + 1)
    }
    assert len(samples) == 1, "non-deterministic output on the same native build"
    output(verified=args.repeats, restored=args.restore)


if __name__ == "__main__":
    main()
