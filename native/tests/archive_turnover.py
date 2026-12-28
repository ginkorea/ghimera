"""Run the frozen inventory through real collection, drain and offline readback."""

import argparse
import gzip
import json
import tempfile
from pathlib import Path

from archive_samples import TURN, inventory, original
from portable_trial import digest, enable, objects, policy, watch_grant, watches


def local_usage(root):
    sizes = dict(files=0, bytes=0, allocated=0)
    for name in ("out", "state", "research", "originals"):
        for f in (root / name).rglob("*"):
            if f.is_file():
                info = f.stat()
                sizes["files"] += 1
                sizes["bytes"] += info.st_size
                sizes["allocated"] += info.st_blocks * 512
    return sizes


def collect(b, watch, config, i, seed):
    b.page(TURN["url"], original(i, seed).decode())
    (report,) = b.call(
        "run",
        *b.options(),
        "--native-only",
        "--raw-store",
        "--publication",
        config,
        "--run-id",
        TURN["run"].format(edition=i),
        watch,
    )
    feed = report["feed"]
    assert feed["written"] == 1 and not feed["delivery_pending"], report
    (batch,) = feed["batches"]
    return batch["publication_id"]


def recover(stream, ids, seed):
    assert len(ids) == len(set(ids)) == TURN["expected"]["receipts"]
    previous = ""
    total = 0
    for i, delivery in enumerate(ids, 1):
        wire = (stream / f"complete/{i:020d}.json").read_bytes()
        manifest = json.loads(wire)
        assert manifest["delivery_id"] == delivery and manifest["sequence"] == i
        assert manifest.get("previous_manifest_sha256", "") == previous
        previous = digest(wire)
        assert manifest["producer"] == TURN["producer"] and manifest["mode"] == "standing"
        assert (
            manifest["destination"] == TURN["destination"] and manifest["source"] == TURN["source"]
        )
        assert manifest["records"] == 1 and manifest["approval"]["id"] == TURN["grant"]
        members = objects(stream, manifest)
        row = json.loads(gzip.decompress(members[manifest["objects"][0]["name"]]))
        assert row["version"] == i and row["item_id"] == TURN["item"]
        assert row["title"] == TURN["title"] and row["url"] == TURN["url"]
        assert row["text"] == TURN["text"].format(edition=i)
        watch = row["watch"]
        assert watch["watch_id"] == TURN["watch"] and watch["spec_sha256"] == manifest["revision"]
        assert watch["run_id"] == TURN["run"].format(edition=i)
        raw = row["provider_record"]["raw"]
        body = members[raw["key"]]
        assert body == original(i, seed) and digest(body) == raw["sha256"] == watch["body_sha256"]
        total += len(body)
    assert total == TURN["source_bytes"]
    return previous


def control():
    seed = "edition"
    samples = []
    ids = []
    with tempfile.TemporaryDirectory() as folder:
        with watches.bench() as b:
            recipe = b.watch(TURN["watch"], extra="[sites.extraction]\nmin_body_chars=1")
            destinations = [dict(id=TURN["destination"], directory=folder, prefix="approved/")]
            config = enable(
                b, policy(b.root, TURN["producer"], destinations, [watch_grant(b, recipe)])
            )
            for _ in range(TURN["warmup"] + TURN["windows"]):
                for _ in range(TURN["editions_per_window"]):
                    ids.append(collect(b, recipe, config, len(ids) + 1, seed))
                (result,) = b.call("publish", "run", config)
                assert result["publication"]["pending"] == 0
                samples.append(local_usage(b.root))
        recover(Path(folder) / "approved/portable/v1/a/news", ids, seed)
    return samples


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    watches.BINARY = args.binary.resolve()
    inventory()
    print(json.dumps(dict(control=control())))
