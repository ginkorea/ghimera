"""Price a native S3 handoff from approval through verified local projection removal."""

import argparse
import collections
import contextlib
import gzip
import json
import multiprocessing
import resource
import sys
import tempfile
from pathlib import Path

from benchmark_storage import counters, difference
from sustained_report import ROOT, digest
from trial_cost import storage, timed_command

sys.path.insert(0, str(ROOT / "native/tests"))
import portable_s3 as s3  # noqa: E402
from portable_trial import SHARED, deliver, enable, objects, policy, watch_grant  # noqa: E402
from test_watch_command import Bench  # noqa: E402

FIXTURE = ROOT / "native/tests/fixtures/portable-reclamation.json"
PLAN = json.loads(FIXTURE.read_bytes())


def receive(root, connection):
    """Isolate fixture counters from both native operations and test-driver I/O."""
    start = counters()
    with connection, s3.receiver(root) as server:
        server.pause = "/none/"
        server.offline = True
        connection.send(s3.target(server))
        assert connection.recv() == "resume"
        server.offline = False
        connection.send(True)
        while (action := connection.recv()) == "readback":
            connection.send(server.read_bytes[200])
        assert action == "finish"
        assert set(server.puts.values()) == {PLAN["puts_per_key"]}
        assert set(server.puts) <= set(server.gets)
        failure = PLAN["failure"]
        assert server.read_status[failure["status"]] == failure["attempts"]
        cpu = resource.getrusage(resource.RUSAGE_SELF)
        connection.send(
            dict(
                puts=server.puts.total(),
                reads=server.read_status,
                uploaded=server.put_bytes.total(),
                downloaded=server.read_bytes[200],
                errors=server.read_bytes.total() - server.read_bytes[200],
                metrics=dict(
                    cpu=cpu.ru_utime + cpu.ru_stime,
                    peak_kib=cpu.ru_maxrss,
                    **difference(counters(), start),
                ),
            )
        )


@contextlib.contextmanager
def recipient(root):
    ctx = multiprocessing.get_context("spawn")
    local, other = ctx.Pipe()
    process = ctx.Process(target=receive, args=(root, other))
    process.start()
    other.close()
    try:
        with local:
            yield local
    finally:
        process.join(5)
        if process.is_alive():
            process.kill()
            process.join()
    assert process.exitcode == 0


class Meter(Bench):
    def __init__(self, root, binary):
        super().__init__(root)
        self.binary = binary
        self.phase = "provision"
        self.costs = collections.defaultdict(collections.Counter)

    def call(self, *args, code=0):
        result, cost = timed_command([self.binary, *args], env=s3.ENV, expected=code)
        self.costs[self.phase].update(starts=1, **cost)
        return [result]


def readback(stream, expected):
    ids = []
    for path in sorted((stream / "complete").glob("*.json")):
        manifest = json.loads(path.read_bytes())
        parts = objects(stream, manifest)
        member = manifest["objects"][0]
        row = json.loads(gzip.decompress(parts[member["name"]]))
        assert row["version"] == manifest["sequence"] == len(ids) + 1
        ids.append(manifest["delivery_id"])
        if member["role"] == "items":
            raw = row["provider_record"]["raw"]
            assert parts[raw["key"]].decode() == SHARED["original"].format(
                edition=PLAN["editions"][row["version"] - 1]
            )
        else:
            assert member["role"] == "metadata" and "provider_record" not in row
    assert ids == expected


def handoff(bench, remote, target, grant):
    watch = bench.watch(PLAN["watch"])
    approval = watch_grant(bench, watch, PLAN["destination"])
    config = enable(
        bench,
        policy(
            bench.root,
            PLAN["producer"],
            [target],
            [dict(approval, originals=grant)],
            retention=dict(min_age_seconds=0, max_entries=64, max_bytes=1048576),
            retry_seconds=60,
        ),
    )
    bench.phase = "collect"
    ids = [
        deliver(bench, config, watch, f"notice-{i}", name)
        for i, name in enumerate(PLAN["editions"])
    ]
    assert len(set(ids)) == PLAN["complete_manifests"]
    bench.phase = "offline"
    (attempt,) = bench.call("publish", "run", config, code=1)
    assert attempt["unresolved"] == PLAN["failure"]["unresolved"]
    assert attempt["publication"]["states"] == {"uncertain": 1, "queued": PLAN["failure"]["queued"]}
    remote.send("resume")
    assert remote.recv()
    bench.phase = "reconcile"
    (one,) = bench.call("publish", "reconcile", config, ids[0])
    assert one["verified"] == 1
    bench.phase = "publish"
    (batch,) = bench.call("publish", "run", config)
    assert batch["verified"] == len(ids) - 1 and not batch["publication"]["pending"]
    return config, ids


def reclaim(bench, config, grant, remote):
    def transferred():
        remote.send("readback")
        return remote.recv()

    args = ("publish", "reclaim", config, PLAN["destination"], "0")
    projections = bench.root / "out/.ghimera-metadata"
    before = storage(projections)
    bench.phase = "preview"
    initial = transferred()
    (plan,) = bench.call(*args)
    preview = transferred()
    assert plan["through"] == PLAN["complete_manifests"]
    assert plan["eligible"] == before["files"] == PLAN["grants"][grant]["reclaimed"]
    assert (plan["bytes"], plan["allocated_bytes"]) == (before["logical"], before["allocated"])
    if plan["eligible"]:
        bench.phase = "apply"
        (done,) = bench.call(*args, "--apply", plan["review_sha256"])
        assert done == dict(plan, applied=True)
    applied = transferred()
    bench.phase = "repeat"
    (repeat,) = bench.call(*args)
    assert not repeat["eligible"] and not storage(projections)["files"]
    (run,) = bench.call("publish", "run", config)
    assert run["verified"] == PLAN["new_deliveries_on_replay"] and not run["unresolved"]
    rows = bench.delivered()
    assert len(rows) == PLAN["originals_retained"]
    assert len({row["watch"]["body_sha256"] for row in rows}) == PLAN["distinct_versions"]
    for row in rows:
        raw = row["provider_record"]["raw"]
        expected = SHARED["original"].format(edition=PLAN["editions"][row["version"] - 1])
        assert gzip.decompress((bench.root / "out" / raw["key"]).read_bytes()).decode() == expected
    assert applied == transferred()
    assert (applied - preview) == 2 * (preview - initial) == plan["readback_budget_used"]
    assert plan["readback_budget_used"] <= plan["max_bytes"]
    return dict(
        **before,
        reserved_readback=plan["readback_budget_used"],
        preview_bytes=preview - initial,
        apply_bytes=applied - preview,
    )


def measure(binary, grant):
    with tempfile.TemporaryDirectory() as destination:
        root = Path(destination)
        with tempfile.TemporaryDirectory() as local, recipient(root) as remote:
            bench = Meter(local, binary)
            config, ids = handoff(bench, remote, remote.recv(), grant)
            removed = reclaim(bench, config, grant, remote)
            remote.send("finish")
            service = remote.recv()
        # Both the sender and the S3 fixture are gone. Only recipient bytes remain.
        stream = root / "bucket/fixed/portable/v1/node/remote"
        readback(stream, ids)
        report, cost = timed_command([binary, "publish", "verify", stream])
        assert report["deliveries"] == report["records"] == PLAN["observations"]
        assert report["originals"] == PLAN["grants"][grant]["originals"]
        stored = storage(stream)
        assert stored["logical"] == service["uploaded"]
        assert stored["files"] == service["puts"] == 1 + len(ids) + PLAN["grants"][grant]["objects"]
        return dict(
            grant=grant,
            versions=PLAN["distinct_versions"],
            native=bench.costs,
            receiver=service,
            offline_verifier=cost,
            destination=stored,
            reclaimed=removed,
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    binary = args.binary.resolve()
    for i in range(PLAN["trials"]):
        for grant in PLAN["grants"]:
            row = dict(binary_sha256=digest(binary), plan=digest(FIXTURE), trial=i + 1)
            print(json.dumps(dict(row, **measure(binary, grant))), flush=True)


if __name__ == "__main__":
    main()
