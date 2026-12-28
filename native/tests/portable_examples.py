"""Check the public sample tree from a receiver with no producer state."""

import argparse
import gzip
import json
import shutil
import subprocess
import tempfile
from collections import Counter
from pathlib import Path

from portable_trial import SHARED, consume, digest, objects

ROOT = Path(__file__).resolve().parents[2]
EXAMPLES = ROOT / "examples/publication/portable/v1"


def generate(binary, directory):
    from portable_research import direct, research
    from portable_service import watch_and_mission
    from portable_trial import media, metadata_only, request_scope, shared, watches

    directory.mkdir(mode=0o700, parents=True, exist_ok=False)
    watches.BINARY = binary
    shared(binary, directory)
    request_scope(directory)
    metadata_only(directory)
    media(directory)
    watch_and_mission(binary, directory)
    with tempfile.TemporaryDirectory() as target:
        root = Path(target)
        direct(binary, root)
        research(binary, root)
        for producer in (root / "portable/v1").iterdir():
            shutil.copytree(producer, directory / producer.name)


def validators():
    from jsonschema import Draft202012Validator, FormatChecker

    result = {}
    for file in (ROOT / "docs/schemas").glob("*.json"):
        schema = json.loads(file.read_bytes())
        Draft202012Validator.check_schema(schema)
        result[file.stem] = Draft202012Validator(schema, format_checker=FormatChecker())
    result["publication-config-1"].validate(
        json.loads((ROOT / "native/deploy/publication.json").read_bytes())
    )
    archive = ROOT / "examples/archives"
    result["publication-config-1"].validate(json.loads((archive / "publication.json").read_bytes()))
    for seal in archive.glob("*/*/*/archive/v1/complete/*.json"):
        assert digest(seal.read_bytes()) == seal.stem
        result["archive-1"].validate(json.loads(seal.read_bytes()))
    return result


def verify(binary, directory, schemas):
    def validate(key, obj):
        if schemas:
            schemas[key].validate(obj)

    receipts = set()
    inventory = {}
    counts = Counter()
    for owner_path in sorted(directory.glob("*/*/producer.json")):
        stream = owner_path.parent
        owner = json.loads(owner_path.read_bytes())
        validate("publication-1", owner)
        report = json.loads(
            subprocess.check_output([binary, "publish", "verify", stream], timeout=15)
        )
        assert report["installation_sha256"] == owner["installation_sha256"]
        assert report["producer"] == stream.parent.name == owner["producer"]
        assert report["destination"] == stream.name == owner["destination"]
        previous = None
        markers = sorted((stream / "complete").glob("*.json"))
        assert len(markers) == report["deliveries"]
        seen = set()
        for seq, marker in enumerate(markers, 1):
            wire = marker.read_bytes()
            m = json.loads(wire)
            validate("publication-1", m)
            assert m["sequence"] == seq and marker.name == f"{seq:020d}.json"
            assert m.get("previous_manifest_sha256") == previous
            previous = digest(wire)
            assert m["delivery_id"] not in receipts
            receipts.add(m["delivery_id"])
            if m["producer"] in SHARED["producers"]:
                inventory[m["producer"] + str(seq)] = m["delivery_id"]
            content = objects(stream, m)
            for member in m["objects"]:
                seen.add(stream / member["key"])
                data = content[member["name"]]
                role = member["role"]
                counts[role] += 1
                if role == "result":
                    text = gzip.decompress(data)
                    assert member["original_sha256"] == digest(text)
                    assert len(text) == member["original_bytes"]
                    result = json.loads(text)
                    validate("research-evidence-1", result)
                    assert report["citations"] == 3
                    assert report["relationships"] == int("delegation" in result)
                if role in {"items", "metadata", "bindings"}:
                    lines = data if role == "bindings" else gzip.decompress(data)
                    assert lines.endswith(b"\n")
                    for line in lines.splitlines():
                        validate("publication-rows-1", json.loads(line))
        assert seen == set((stream / "objects").glob("*/*"))
        assert report["last_manifest_sha256"] == previous
    assert len(receipts) == 15
    assert counts == dict(items=10, raw=10, metadata=3, result=2, bindings=1, media=1)
    assert consume(directory, inventory) == SHARED["counts"]
    print("Verified", len(receipts), "unique deliveries and", sum(counts.values()), "member links")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--generate", type=Path)
    parser.add_argument("--schemas", action="store_true")
    args = parser.parse_args()
    if args.generate:
        generate(args.binary, args.generate)
    verify(args.binary, args.generate or EXAMPLES, validators() if args.schemas else {})
