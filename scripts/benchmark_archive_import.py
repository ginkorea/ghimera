"""Follow one shared original across production batches, publication and offline restore."""

import argparse
import gzip
import json
import tempfile
from pathlib import Path

from benchmark_archive_turnover import Measured
from trial_cost import storage

from archive_trial import apply, options, stream_at  # isort: skip
from artifact_samples import bulk_import, sha
from control_artifacts import publish
from portable_trial import enable, objects, policy, watch_grant, watches


def prepare(b, folder, data, args):
    name = "ports.jsonl" if args.plain else "ports.jsonl.gz"
    watch = b.watch("harbour", source="web_news", schema=2)
    head = watch.read_text().split("seeds =")[0]
    watch.write_text(
        head
        + f"""max_items_per_run = {min(4000, args.rows)}
[[sites.seeds]]
kind = "artifact"
url = "https://one.test/{name}"
[sites.seeds.artifact]
format = "jsonl"
retain_original = true
deliver_original = true
max_objects = {args.rows}
"""
    )
    publish(b, name, data, origin="https://one.test/")
    setup = policy(
        b.root,
        "a",
        [dict(id="news", directory=folder, prefix="approved/")],
        [watch_grant(b, watch)],
    )
    if args.archive:
        setup["archive"] = options(args.archive, args.input)
    return watch, enable(b, setup)


def collect(b, folder, data, args):
    watches.BINARY = args.previous or args.binary
    watch, config = prepare(b, folder, data, args)
    run = ("run", *b.options(), "--raw-store", "--native-only", "--publication", config, "--run-id")
    (receipt,) = b.call(*run, "release", watch)
    feed = receipt["feed"]
    if args.previous:
        assert feed["delivery_pending"] and not feed["written"]
        assert feed["batches"] == [dict(refused="expanded_limit")], feed
        (initial,) = (b.root / "out").rglob("*.items.jsonl.gz")
        before = initial.read_bytes()
        watches.BINARY = args.binary
        b.call(*run, "upgrade", watch)
        assert list((b.root / "out").rglob("*.items.jsonl.gz")) == [initial]
        assert initial.read_bytes() == before
    else:
        for offset in range(0, args.rows, 4000):
            if offset:
                (receipt,) = b.call(*run, f"resume-{offset}", watch)
                feed = receipt["feed"]
            assert feed["written"] == min(4000, args.rows - offset), str(feed)[:600]
            assert not feed["delivery_pending"]
    (result,) = b.call("publish", "run", config)
    deliveries = (args.rows + 1999) // 2000
    assert result["verified"] == deliveries and not result["unresolved"], result
    stream = stream_at(folder)
    out = dict(
        source_bytes=len(data),
        source_sha256=sha(data),
        records=args.rows,
        deliveries=deliveries,
        portable=storage(stream),
        local=storage(b.root / "out"),
        state=storage(b.root / "state"),
    )
    if args.archive:
        seals = []
        through = 0
        while through < deliveries:
            seal = apply(b, config, through)
            assert seal["first"] == through + 1 <= seal["through"] <= deliveries
            assert seal["expanded_bytes"] <= 16 << 20
            seals.append(seal)
            through = seal["through"]
        assert sum(s["rows"] for s in seals) == args.rows
        assert not b.call("publish", "archive", config, "news", 0)[0]["rows"]
        out.update(seals=seals, recipient=storage(stream))
    (replay,) = b.call(*run, "replay", watch)
    assert not replay["feed"]["written"] and not b.call("publish", "run", config)[0]["verified"]
    assert len(list((stream / "complete").glob("*.json"))) == deliveries
    out.update(costs=b.metrics, peaks=b.peaks)
    return out


def readback(stream, data, out, previous):
    row = gzip_bytes = expanded = 0
    ids = set()
    for seq in range(1, out["deliveries"] + 1):
        manifest = json.loads((stream / f"complete/{seq:020d}.json").read_bytes())
        assert manifest["sequence"] == seq
        items, raw = manifest["objects"]
        members = objects(stream, manifest)
        assert members[raw["name"]] == data
        wire = gzip.decompress(members[items["name"]])
        gzip_bytes += items["bytes"]
        expanded += len(wire)
        for line in wire.splitlines():
            record = json.loads(line)
            evidence = record["provider_record"]
            assert record["version"] == 1 and record["item_id"] not in ids
            ids.add(record["item_id"])
            assert json.loads(record["text"]) == {"id": str(row), "value": f"Port {row}"}
            row += 1
            assert evidence["raw"]["key"] == raw["name"]
            assert evidence["raw"]["bytes"] == (0 if previous else len(data))
            if previous:
                assert record["provenance"]["version"] == "0.6.0"
            source = evidence["artifact"]
            assert source["source_sha256"] == evidence["raw"]["sha256"] == out["source_sha256"]
            assert source["source_bytes"] == len(data)
            assert source["row"] == row and source["locator"] == f"file#{row}"
    assert row == out["records"]
    out.update(gzip_bytes=gzip_bytes, expanded_bytes=expanded)


def trial(args):
    plain, packed, _ = bulk_import(args.rows)
    data = plain if args.plain else packed
    with tempfile.TemporaryDirectory() as folder, tempfile.TemporaryDirectory() as consumer:
        with tempfile.TemporaryDirectory() as root:
            out = collect(Measured(root, []), folder, data, args)
        assert not Path(root).exists()
        stream = stream_at(folder)
        receiver = Measured(consumer, [])
        if args.archive:
            # The receiver must reconstruct the exact v1 item members from the sealed rows.
            for completion in (stream / "complete").glob("*.json"):
                items, _ = json.loads(completion.read_bytes())["objects"]
                (stream / items["key"]).unlink()
            target = receiver.root / "a/news"
            target.parent.mkdir(mode=0o700)
            for seal in reversed(out["seals"]):
                (result,) = receiver.call(
                    "publish", "archive-verify", stream, seal["archive_sha256"], "--restore", target
                )
                assert result["records"] == seal["rows"] and result["restored"], result
                if seal["first"] > 1:
                    receiver.call("publish", "verify", target, code=1)
            stream = target
            out["restored"] = storage(stream)
        (verified,) = receiver.call("publish", "verify", stream)
        assert verified["records"] == args.rows, verified
        readback(stream, data, out, args.previous)
        out.update(receiver=receiver.metrics, receiver_peaks=receiver.peaks)
        return out


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--rows", type=int, default=4000)
    parser.add_argument("--plain", action="store_true")
    parser.add_argument("--previous", help="exercise the pending 0.6.0 outbox")
    parser.add_argument("--archive", choices=["jsonl-zstd", "parquet-zstd"])
    parser.add_argument("--input", choices=["direct", "recipient"], default="recipient")
    args = parser.parse_args()
    if args.previous and (args.archive or args.rows > 2000):
        parser.error("use a single pre-archive v1 delivery for the upgrade check")
    print(json.dumps(trial(args)))
