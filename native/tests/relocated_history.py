"""Read back the exhaustive history fixture using only a relocated installation."""

import argparse
import gzip
import json
import platform
import shutil
import tempfile
from base64 import urlsafe_b64decode
from pathlib import Path

from artifact_samples import sha
from control_delegation import read_items
from control_resilience import fenced, maintenance
from relocated_bundle import check_command, isolated, restore_snapshot

EXPECTED = json.loads((Path(__file__).parent / "fixtures/resilience-relocation.json").read_bytes())


def location(item):
    artifact = item["provider_record"]["artifact"]
    # Suffix windows use physical line numbers relative to the pinned part.
    coordinate = artifact["row"] if "key" in artifact else artifact["locator"]
    return artifact["source_sha256"], coordinate


def deliveries(folder):
    originals, delivered = {}, {}
    for item in read_items(folder):
        key = item["provider_record"]["raw"].pop("key")
        if key not in originals:
            originals[key] = sha(gzip.decompress((folder / key).read_bytes()))
        here = location(item)
        assert originals[key] == here[0] == item["watch"]["body_sha256"]
        assert here not in delivered
        delivered[here] = item
    return delivered


def journals(execute, root):
    """Verify journal seals, raw bytes and the exact set of delivered versions per study."""
    research, jobs, manifests = {}, set(), {}
    edges = empty = 0
    for run in sorted((root / "research").glob("*.retired")):
        execute(*check_command(run.stem))
        result = json.loads((run.with_suffix(".output") / "result.json").read_bytes())
        evidence = result["harvest"]["delegation"]
        request = evidence["request"]
        job = request["collection_id"]
        assert request["run_id"] == run.stem and job not in jobs
        jobs.add(job)
        rows = deliveries(root / "state/missions" / job)
        assert len(rows) == len(evidence["records"])
        if not rows:
            assert evidence["status"] == "partial" and not evidence["usage"]["units"]
            empty += 1
        for record in evidence["records"]:
            item = record["item"]
            here = location(item)
            assert item == rows.pop(here) and here not in research
            research[here] = item
            if item["title"] == "manifest":
                digest = here[0]
                raw = urlsafe_b64decode(evidence["originals"][digest])
                assert sha(raw) == digest and digest not in manifests
                manifests[digest] = json.loads(raw)
        assert not rows
        assert all(edge["present"] for edge in evidence["relationships"])
        edges += len(evidence["relationships"])
    return research, jobs, manifests, edges, empty


def member(manifest, proof, digest):
    if manifest["release"] != proof["release"]:
        return False
    return any(
        part["path"] == proof["part"]
        and part["format"] == proof["encoding"]
        and part["sha256"] == digest
        for part in manifest["parts"]
    )


def compare(monitor, collect, research, manifests):
    assert monitor.keys() == collect.keys() == research.keys()
    joins = rejected = 0
    for here, watch in monitor.items():
        private, returned = collect[here], research[here]
        assert watch["text"] == private["text"] == returned["text"]
        assert private["version"] == returned["version"] == 1
        proof = watch["provider_record"]["artifact"]
        assert proof == private["provider_record"]["artifact"]
        study = returned["provider_record"]["artifact"]
        if "manifest_sha256" not in proof or "manifest_sha256" in study:
            assert study == proof
            continue
        for key in ("key", "encoding", "row", "source_sha256"):
            assert study[key] == proof[key]
        manifest = manifests[proof["manifest_sha256"]]
        assert member(manifest, proof, here[0])
        joins += 1
        # A reused filename and row number cannot establish release membership.
        (other,) = (m for m in manifests.values() if m["release"] != proof["release"])
        (wrong,) = (p for p in other["parts"] if p["path"] == proof["part"])
        assert not member(manifest, proof, wrong["sha256"])
        rejected += 1
    return joins, rejected


def records_digest(rows):
    # The tuple includes the immutable item identity, version, original and
    # every native coordinate, including offsets and timing for tracks.
    record_bytes = sorted(
        json.dumps(
            [item["item_id"], item["version"], item["provider_record"]["artifact"], item["text"]],
            separators=(",", ":"),
            sort_keys=True,
        )
        for item in rows.values()
    )
    return sha("\n".join(record_bytes).encode())


def verify_history(execute, root, digest, kind, proof=None):
    spec = EXPECTED["sources"][kind]
    audit = restore_snapshot(execute, digest, proof)
    assert audit["checked_research_archives"] == spec["archives"]
    assert audit["pending_deliveries"] == EXPECTED["pending_deliveries"]
    assert audit["checked_raw_links"] == spec["rows"] * len(EXPECTED["modes"])
    research, jobs, manifests, direct, empty = journals(execute, root)
    assert len(jobs) == spec["archives"] and direct == spec["direct"]
    assert empty == (EXPECTED["empty_limited_hls_return"] if kind == "hls" else 0)
    monitor = deliveries(root / "out")
    collect = {}
    for folder in (root / "state/missions").iterdir():
        if folder.name not in jobs:
            items = deliveries(folder)
            assert collect.keys().isdisjoint(items)
            collect.update(items)
    joins, rejected = compare(monitor, collect, research, manifests)
    assert joins == rejected == spec["joins"]
    digests = sorted({key for key, _ in monitor})
    assert len(monitor) == spec["rows"] and len(digests) == spec["digests"]
    occurrences = (
        sorted(item["provider_record"]["artifact"]["record_sha256"] for item in monitor.values())
        if kind in {"warc", "cdx", "cdxj"}
        else []
    )
    assert len(set(occurrences)) == len(occurrences)
    return dict(
        snapshot_sha256=digest,
        records_sha256=dict(
            monitor=records_digest(monitor),
            collect=records_digest(collect),
            research=records_digest(research),
        ),
        rows=len(monitor),
        originals=digests,
        captures=occurrences,
        raw_links=audit["checked_raw_links"],
        archives=len(jobs),
        direct=direct,
        joins=joins,
        rejected=rejected,
        empty=empty,
        pending=audit["pending_deliveries"],
    )


def relocate_history(f, kind, tracer, export=None):
    directory = f.root if not export else export / kind
    if export:
        directory.mkdir(mode=0o700)
    snapshot = directory / "snapshot"
    with fenced(f) as current:
        backup = maintenance(f.binary, "bundle", "backup", current, snapshot, "--apply")
        if export:
            # Preserve a separate copy of the actual stopped producer as
            # witness. Never manufacture a witness by duplicating a backup.
            current = Path(shutil.copytree(current, directory / "current"))
        with isolated(f.binary, current, snapshot, tracer=tracer) as (execute, scratch, _):
            proof = verify_history(execute, scratch / "copy", backup["sha256"], kind)
        if export:
            (directory / "review.json").write_text(
                json.dumps(
                    dict(
                        producer=platform.machine(),
                        binary_sha256=sha(Path(f.binary).read_bytes()),
                        proof=proof,
                    ),
                    sort_keys=True,
                )
            )
        return dict(proof, network_syscalls=0 if tracer else None)


def check_transfer(export, replay):
    assert {d.name for d in export.iterdir()} == EXPECTED["sources"].keys()
    for kind in EXPECTED["sources"]:
        source = export / kind
        reviewed = json.loads((source / "review.json").read_bytes())
        approved = reviewed["proof"]
        result = replay(source, kind, approved["snapshot_sha256"])
        assert result == approved, f"changed transfer for {kind}"
        yield dict(kind=kind, restored=dict(result, network_syscalls=None))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        description="Verify a trusted synthetic transfer on another Linux test host."
    )
    parser.add_argument("binary", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument(
        "--cold-handover",
        action="store_true",
        help="issue a new one-use witness for each synthetic installation and hide the source",
    )
    parser.add_argument("--strace", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("use assertions for offline verification")

    def check(source, kind, digest):
        binary = args.binary.resolve()
        with tempfile.TemporaryDirectory() as tmp:
            current = source / "current"
            vault = proof = None
            if args.cold_handover:
                current = Path(shutil.copytree(current, Path(tmp) / "producer"))
                vault = Path(tmp) / "vault"
                vault.mkdir(mode=0o700)
                operation = ("bundle", "fence", current, vault)
                review = maintenance(binary, *operation)
                assert review["sha256"] == digest
                result = maintenance(binary, *operation, review["review_digest"], "--apply")
                proof = (vault, result["witness"]["witness_sha256"])
                current.rename(Path(tmp) / "retired")
            with isolated(
                binary, current, source / "snapshot", tracer=args.strace, vault=vault
            ) as (execute, scratch, _):
                return verify_history(execute, scratch / "copy", digest, kind, proof)

    for result in check_transfer(args.directory.resolve(), check):
        if args.strace:
            result["restored"]["network_syscalls"] = 0
        print(json.dumps(dict(result, cold_handover=args.cold_handover)), flush=True)
