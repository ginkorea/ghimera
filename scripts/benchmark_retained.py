"""Measure complete native installations at the two frozen retained-study counts."""

import argparse
import hashlib
import json
import os
import resource
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

from benchmark_audit import fenced, populate, research_fixture
from benchmark_service import distribution, usage

PLAN = json.loads(
    (Path(__file__).resolve().parents[1] / "native/tests/fixtures/portable.json").read_bytes()
)
STORES = ("state", "out", "research", "runs", "originals")


def output(**fields):
    print(json.dumps(fields), flush=True)


def storage(root):
    files = logical = allocated = 0
    for here, _, names in os.walk(root):
        for name in names:
            info = os.stat(os.path.join(here, name), follow_symlinks=False)
            files += 1
            logical += info.st_size
            allocated += 512 * info.st_blocks
    return dict(files=files, logical=logical, allocated=allocated)


def timed(binary, *arguments):
    # Keep the child waitable until its final kernel counters have been read.
    start = time.monotonic()
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    with tempfile.TemporaryFile() as result, tempfile.TemporaryFile() as errors:
        with subprocess.Popen(
            [binary, "maintenance", "bundle", *arguments], stdout=result, stderr=errors
        ) as proc:
            os.waitid(os.P_PID, proc.pid, os.WEXITED | os.WNOWAIT)
            final = (Path("/proc") / str(proc.pid) / "io").read_text().splitlines()
            rc = proc.wait()
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
        errors.seek(0)
        result.seek(0)
        assert rc == 0, (arguments[0], rc, errors.read(500), result.read(500))
        metrics = dict(
            seconds=time.monotonic() - start,
            cpu=after.ru_utime + after.ru_stime - before.ru_utime - before.ru_stime,
            **{key: int(value) for key, value in (line.split(": ") for line in final)},
        )
        return json.load(result), metrics


def cold(f, expected, first, options):
    start = time.monotonic()
    with f.running("--raw-store", *options) as proc:
        startup = time.monotonic() - start
        health = f.http("GET", "/health")["research"]
        assert health["retired"] == expected and health["available"] == 1
        key, receipt = first
        samples = []
        for _ in range(31):
            begin = time.perf_counter()
            assert f.http("GET", "/runs/" + key)["archive"] == receipt
            samples.append((time.perf_counter() - begin) * 1000)
        cpu, peak, _ = usage(proc.pid)
        output(
            studies=expected,
            phase="process_restart",
            startup_seconds=startup,
            first_lookup_ms=samples[0],
            repeated=distribution(samples[1:]),
            controller_cpu=cpu,
            peak_kib=peak,
        )


def generate(binary, root, counts, interval):
    # The compact input fixture uses a real model endpoint returning an empty
    # search. Publication of distinct seeded editions is tested in turnover.
    if any((root / str(size)).exists() for size in counts):
        raise FileExistsError("use a fresh private root for retained studies")
    tempfile.tempdir = str(root)
    started = time.monotonic()

    def checkpoint(f, count, first, options):
        if count not in counts:
            return
        cold(f, count, first, options)
        dest = root / str(count)
        if count != counts[-1]:
            with fenced(f) as installation:
                saved, elapsed = timed(binary, "backup", installation, dest, "--apply")
                assert saved["checked_research_archives"] == count
                output(
                    studies=count,
                    phase="intermediate_snapshot",
                    metrics=elapsed,
                    sha256=saved["sha256"],
                )

    with research_fixture(str(binary), research_jobs=1) as (f, server, _):
        f.free("one")
        try:
            populate(f, counts[-1], interval, [], [], checkpoint=checkpoint)
            server.shutdown()
            with fenced(f) as installation:
                assert sum(1 for _ in (installation / "research").glob("*.retired")) == counts[-1]
            for name in STORES:
                (f.root / name).rename(installation / name)
            installation.rename(root / str(counts[-1]))
        except BaseException:
            # Preserve long-running qualification evidence for diagnosis.
            f.root.rename(root / ("interrupted-" + f.root.name))
            raise
    output(phase="populated", studies=counts[-1], seconds=time.monotonic() - started)


def qualify(binary, root, count):
    source = root / str(count)
    metrics = {}
    sizes = {}

    def call(name, *arguments):
        result, cost = timed(binary, *arguments)
        metrics[name] = cost
        output(phase=name, studies=count, metrics=cost)
        return result

    def inspect(name, path):
        result = call(name, "audit", path)
        sizes[name] = storage(path)
        assert result["checked_research_archives"] == count
        assert result["bytes"] == sizes[name]["logical"] and result["files"] == sizes[name]["files"]
        return result["sha256"]

    digest = inspect("original", source)
    packed = root / f"{count}-gzip"
    snapshot = root / f"{count}-backup"
    restored = root / f"{count}-restored"
    binding = root / f"{count}-conversion.json"
    if not packed.exists():
        args = ("repack", source, packed, "gzip")
        plan = call("preview", *args)
        assert plan["sha256"] == digest and plan["review"]["eligible_files"] >= count
        assert shutil.disk_usage(root).free > plan["review"]["estimated_workspace_bytes"]
        applied = call("conversion", *args, plan["review_digest"], "--apply")
        assert applied["sha256"] == digest and applied["applied"]
        with binding.open("x") as proof:
            json.dump(applied, proof)
    conversion = json.loads(binding.read_bytes())
    assert conversion["sha256"] == digest and conversion["applied"]
    current = inspect("converted", packed)
    assert conversion["converted_sha256"] == current
    if not snapshot.exists():
        backup = call("backup", "backup", packed, snapshot, "--apply")
        assert backup["sha256"] == current
    checked = call("verify", "verify", snapshot, current)
    assert checked["sha256"] == current
    if not restored.exists():
        args = ("restore", snapshot, restored, current, "--current", packed)
        plan = call("reconcile", *args)
        assert plan["current_matches"]
        done = call("restore", *args, "--reconciled", plan["review_digest"], "--apply")
        assert done["applied"] and done["sha256"] == current
    assert inspect("restored", restored) == current
    assert inspect("preserved", source) == digest
    output(
        phase="qualified",
        studies=count,
        source=digest,
        converted=current,
        storage=sizes,
        metrics=metrics,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument("action", choices=("populate", "verify", "both"))
    parser.add_argument("--quick", action="store_true")
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    sizes = [3, 12] if args.quick else PLAN["retained_studies"]
    root = args.directory.resolve()
    root.mkdir(mode=0o700, exist_ok=True)
    info = root.stat()
    assert info.st_uid == os.getuid() and not info.st_mode & 0o077
    binary = args.binary.resolve()
    output(
        binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
        counts=sizes,
        journal=os.getenv("GHIMERA_JOURNAL_STORAGE", "plain"),
        result=os.getenv("GHIMERA_RESULT_STORAGE", "plain"),
    )
    if args.action != "verify":
        generate(binary, root, sizes, 3 if args.quick else 120)
    if args.action != "populate":
        for size in sizes:
            qualify(binary, root, size)


if __name__ == "__main__":
    main()
