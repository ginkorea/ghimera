"""Confirm the published object through every mode without sharing request grants."""

import argparse
import json
import os
import signal
import threading
from pathlib import Path
from unittest.mock import patch

from control_artifacts import idle, launch
from control_delegation import approve, read_items, research_fixture, returned
from control_ranges import Publisher as Blocked
from control_resilience import fenced, maintenance
from control_transfers import FILM, Publisher, checkpoint, film_source, receipt, restore_prefix

SPEC = json.loads((Path(__file__).parent / "fixtures/resilience-confirmation.json").read_bytes())
RELOCATION = json.loads(
    (Path(__file__).parent / "fixtures/resilience-confirmation-restore.json").read_bytes()
)
EXPECTED = SPEC["expected"]
RANGES = EXPECTED["ranges_per_mode"]


def one(folder):
    (item,) = read_items(folder)
    assert [item["version"]] == EXPECTED["versions_per_mode"]
    assert item["provider_record"]["artifact"]["sha256"] == FILM["sha256"]
    return item


def concurrent(binary, original):
    """Collect in a second installation while the first holds the original open."""
    plan = RELOCATION["additional_work"]
    with research_fixture(binary) as (f, server, base):
        server.RequestHandlerClass = Publisher
        _, _, options, _ = film_source(f, server, base)
        with f.running(*options, replay=False):
            mission = launch(f, plan["profile"], "separate")
            f.reach(mission, "completed")
            item = one(f.root / "state/missions")
            assert [item["version"]] == plan["versions"]
            assert server.calls == plan["ranges"]
            assert original.read_bytes() == server.video
            assert not read_items(f.root / "out") and checkpoint(f) is None
            return server.calls


def relocate(f, binary, original, content):
    first = checkpoint(f)
    backup, preview = restore_prefix(f, binary, published=True)
    assert checkpoint(f) == first and original.read_bytes() == content
    results = dict(
        verified_offset=first["offset"],
        pending_transfers=backup["partial_transfers"],
        protected_partials=preview["retained_partial_files"],
        reclaimable_bytes=preview["reclaimable_logical_bytes"],
        committed_references=backup["original_references"],
        verified_objects=backup["private_objects"],
    )
    assert results == RELOCATION["during_interruption"]
    return results


def shared(binary, previous, *, relocation=False):
    extra = {}
    with research_fixture(binary) as (f, server, base):
        server.RequestHandlerClass = Publisher
        catalog, file, options, store = film_source(f, server, base)
        original = store / FILM["sha256"]
        with patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)):
            with f.running(*options, replay=False, kill=True) as proc:
                approve(f, file, catalog)
                initial = launch(f, "collect", "one")
                f.reach(initial, "completed")
                assert server.calls == RANGES and original.read_bytes() == server.video
                first = one(f.root / "state/missions")
                stat = original.stat()
                server.RequestHandlerClass = Blocked
                server.calls, server.change = [], False
                server.entered, server.go = threading.Event(), threading.Event()
                watch = launch(f, "monitor", "independent", run_now=True)
                try:
                    assert server.entered.wait(15), server.calls
                    assert server.calls == RANGES[:2] and checkpoint(f)["offset"] == RANGES[1]
                    (stage,) = store.glob(".partial-*")
                    size = 0 if stage.samefile(original) else stage.stat().st_size
                    key = (
                        "peak_staged_data_bytes_previous"
                        if previous
                        else "additional_staged_data_bytes"
                    )
                    assert size == EXPECTED[key]
                    if relocation:
                        extra["concurrent_ranges"] = concurrent(binary, original)
                        assert server.calls == RANGES[:2] and stage.samefile(original)
                        assert checkpoint(f)["offset"] == RANGES[1]
                    proc.kill()
                    assert proc.wait(timeout=5) == -signal.SIGKILL
                finally:
                    server.go.set()
            assert not read_items(f.root / "out")
            if relocation:
                assert original.stat().st_mtime_ns == stat.st_mtime_ns
                extra["restored"] = relocate(f, binary, original, server.video)
                assert server.calls == RANGES[:2] and original.stat().st_ino != stat.st_ino
                stat = original.stat()
            with f.running(*options, replay=False):
                idle(f, watch)
                if not read_items(f.root / "out"):
                    f.act(watch, "run_now", key="resume")
                    idle(f, watch)
                resumed = server.calls[:]
                assert resumed == RANGES[:1] + EXPECTED["permitted_retry_offsets"] + RANGES[1:]
                assert one(f.root / "state/missions") == first
                live = one(f.root / "out")
                server.calls = []
                server.RequestHandlerClass = Publisher
                study = launch(f, "study", "independent", delegation=dict(binding="notices"))
                evidence, _ = returned(f, study)
                assert evidence["usage"]["units"] == EXPECTED["research_debits"]
                assert server.calls == RANGES and one(f.root / "out") == live
                one(f.root / "state/missions" / study["collection_id"])
                assert (
                    launch(f, "study", "independent", delegation=dict(binding="notices"))["run_id"]
                    == study["run_id"]
                )
            assert server.calls == RANGES
            assert (
                original.stat().st_ino == stat.st_ino
                and original.stat().st_mtime_ns == stat.st_mtime_ns
            )
            assert list(store.iterdir()) == [original] and original.read_bytes() == server.video
            server.shutdown()
            with fenced(f) as root:
                proof = maintenance(binary, "bundle", "audit", root)
                assert proof["original_references"] == EXPECTED["observations"]
                assert proof["private_objects"] == EXPECTED["published_objects"]
                assert proof["checked_research_archives"] == 1
                assert (
                    proof["partial_files"]
                    == proof["partial_transfers"]
                    == proof["pending_deliveries"]
                    == 0
                )
            print(
                json.dumps(
                    dict(
                        previous=previous,
                        extra_bytes=size,
                        ranges=resumed,
                        units=evidence["usage"]["units"],
                        references=proof["original_references"],
                        objects=proof["private_objects"],
                        **extra,
                    )
                ),
                flush=True,
            )


class Change(Publisher):
    def do_GET(self):
        server = self.server
        if self.path == "/film.mp4" and len(server.calls) == 1:
            if server.point == "missing_publication":
                server.publication.rename(server.saved)
            elif server.point == "replaced_validator":
                server.etag = '"replaced"'
        super().do_GET()


def refuse(binary, point):
    with research_fixture(binary) as (f, server, base):
        server.RequestHandlerClass = Change
        _, _, options, store = film_source(f, server, base)
        server.point = point
        path = server.publication = store / FILM["sha256"]
        server.saved = f.root / "offline"
        valid = server.video
        other = valid[:-1] + bytes([valid[-1] ^ 1])
        content = other if point == "wrong_same_size_publication" else valid
        path.write_bytes(content)
        path.chmod(0o600)
        if point == "different_last_byte":
            server.video = other
        expected = {
            "missing_publication": "artifact_storage_conflict",
            "replaced_validator": "artifact_version_changed",
        }.get(point, "artifact_digest_mismatch")
        with (
            patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)),
            f.running(*options, replay=False),
        ):
            watch = launch(f, "monitor", "boundary", run_now=True)
            idle(f, watch)
            failure = receipt(f, watch)
            assert expected in str(failure["refusals"]), failure["refusals"]
            assert not read_items(f.root / "out")
            assert server.calls == (RANGES[:2] if point == "replaced_validator" else RANGES)
            if point == "missing_publication":
                assert not path.exists()
                server.saved.rename(path)
            assert path.read_bytes() == content
            if point == "wrong_same_size_publication":
                path.write_bytes(valid)
            server.video = valid
            server.point = None
            server.etag = FILM["etag"]
            server.calls = []
            f.act(watch, "run_now", key="verified")
            idle(f, watch)
            one(f.root / "out")
            assert checkpoint(f) is None and list(store.iterdir()) == [path]
            assert server.calls == (RANGES[-1:] if point == "missing_publication" else RANGES)
            assert path.read_bytes() == valid
            print(json.dumps(dict(point=point, reason=expected, recovery=server.calls)), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--previous", type=Path, help="unoptimized Milestone 12 binary")
    args = parser.parse_args()
    if not __debug__:
        parser.error("enable assertions")
    if args.previous:
        shared(str(args.previous.resolve()), True)
    binary = str(args.binary.resolve())
    shared(binary, False)
    shared(binary, False, relocation=True)
    for case in SPEC["holds"]:
        refuse(binary, case)
