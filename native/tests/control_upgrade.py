"""Upgrade an interrupted Milestone 11 or 12 range transfer and roll back with settled evidence."""

import argparse
import json
import os
import shutil
import signal
import threading
from pathlib import Path
from unittest.mock import patch

from artifact_samples import sha
from control_artifacts import idle, launch
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request
from control_ranges import Publisher
from control_resilience import fenced, maintenance, refused, rollback_readers
from control_transfers import CHUNK, FILM, checkpoint, film_source
from relocated_bundle import verify_offline


def export_guest(binary, destination, root, stale, digest, run):
    """Transfer the synthetic witness and both source snapshots to the guest."""
    destination.mkdir(mode=0o700)
    latest = maintenance(binary, "bundle", "backup", root, destination / "snapshot", "--apply")
    shutil.copytree(root, destination / "current")
    shutil.copytree(stale, destination / "older")
    (destination / "review.json").write_text(
        json.dumps(dict(digest=latest["sha256"], older=digest, study=run))
    )


def qualify(binary, previous, *, isolated=False, alternate=None, guest=None, verified_prefix=False):
    with research_fixture(previous) as (f, server, base):
        server.RequestHandlerClass = Publisher
        server.calls, server.change = [], False
        server.entered, server.go = threading.Event(), threading.Event()
        catalog, file, options, store = film_source(f, server, base)
        with patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)):
            with f.running(*options, replay=False, kill=True) as proc:
                approve(f, file, catalog)
                watch = launch(f, "monitor", "interrupted", run_now=True)
                assert server.entered.wait(12)
                proc.kill()
                assert proc.wait(timeout=5) == -signal.SIGKILL
                server.go.set()
            saved = checkpoint(f)
            assert saved["offset"] == CHUNK and saved["etag"] == FILM["etag"]
            if verified_prefix:
                assert saved["prefix"] == sha(sha(server.video[:CHUNK]).encode())
            else:
                assert "prefix" not in saved, "expected an unmodified Milestone 11 checkpoint"
            assert not read_items(f.root / "out")
            with fenced(f) as root:
                before = f.root / "before"
                pending = maintenance(binary, "bundle", "backup", root, before, "--apply")
                assert pending["partial_transfers"] == pending["partial_files"] == 1
                stale = (
                    "restore",
                    before,
                    f.root / "too-old",
                    pending["sha256"],
                    "--current",
                    root,
                )
                review = maintenance(binary, "bundle", *stale)["review_digest"]

            f.binary = binary
            with f.running(*options, replay=False):
                idle(f, watch)
                if not read_items(f.root / "out"):
                    f.act(watch, "run_now", key="resume")
                    idle(f, watch)
                offsets = FILM["offsets"]
                resumed = [*offsets[:2], *offsets[1:]]
                assert server.calls == resumed, server.calls
                assert checkpoint(f) is None
                (delivery,) = read_items(f.root / "out")
                assert delivery["version"] == 1
                assert delivery["provider_record"]["artifact"]["sha256"] == FILM["sha256"]
                study = launch(f, "study", "history", delegation=dict(binding="notices"))
                evidence, _ = returned(f, study)
                assert len(evidence["records"]) == 1
                assert server.calls == resumed + offsets
                assert evidence["usage"]["requests"] == len(offsets)
                assert (store / FILM["sha256"]).read_bytes() == server.video

            with fenced(f) as root:
                refused(binary, *stale, "--reconciled", review, "--apply")
                assert not (f.root / "too-old").exists()
                after, dest = f.root / "settled", f.root / "restored"
                backup = maintenance(binary, "bundle", "backup", root, after, "--apply")
                assert backup["partial_transfers"] == backup["partial_files"] == 0
                relocation = []
                if isolated:
                    for target in [None, alternate] if alternate else [None]:
                        relocation.append(
                            verify_offline(
                                binary, root, after, backup["sha256"], study["run_id"], target
                            )
                        )
                recover = ("restore", after, dest, backup["sha256"], "--current", root)
                token = maintenance(binary, "bundle", *recover)["review_digest"]
                assert maintenance(binary, "bundle", *recover, "--reconciled", token, "--apply")[
                    "applied"
                ]
                root.rename(f.root / "fenced-source")
                dest.rename(root)
                rollback_readers(binary, root, bundle=True)

            for f.binary in (previous, binary):
                with f.running(*options, replay=False):
                    assert request(f.sock, "profiles")["delegations"]["notices"]["enabled"]
                    again = launch(f, "study", "history", delegation=dict(binding="notices"))
                    assert again["run_id"] == study["run_id"]
                    assert again["collection_id"] == study["collection_id"]
                    assert returned(f, again)[0] == evidence
                    assert read_items(f.root / "out") == [delivery]
                    assert len(read_items(f.root / "state/missions")) == 1
                    assert list(store.iterdir()) == [store / FILM["sha256"]]
                    assert (store / FILM["sha256"]).read_bytes() == server.video
                assert server.calls == resumed + offsets
            with fenced(f) as root:
                audit = maintenance(binary, "bundle", "audit", root)
                assert audit["pending_deliveries"] == audit["partial_transfers"] == 0
                if guest:
                    export_guest(binary, guest, root, before, pending["sha256"], study["run_id"])
            print(
                json.dumps(
                    dict(
                        **(
                            dict(
                                verified_prefix=saved["prefix"],
                                previous_sha256=sha(Path(previous).read_bytes()),
                            )
                            if verified_prefix
                            else {}
                        ),
                        legacy_offset=CHUNK,
                        offsets=server.calls,
                        delivered=2,
                        originals=1,
                        stale_refused=True,
                        relocation=relocation,
                        rollback_replay_requests=0,
                    )
                ),
                flush=True,
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("previous", type=Path)
    parser.add_argument(
        "--isolated", action="store_true", help="verify a relocated package with bubblewrap"
    )
    parser.add_argument("--alternate", nargs=3, type=Path, metavar=("CLI", "QEMU", "SYSROOT"))
    parser.add_argument(
        "--guest", type=Path, help="new private folder for the synthetic guest trial"
    )
    parser.add_argument(
        "--verified-prefix",
        action="store_true",
        help="require a Milestone 12 checkpoint with a correct first chunk digest chain",
    )
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires assertions")
    qualify(
        str(args.binary.resolve()),
        str(args.previous.resolve()),
        isolated=args.isolated or args.alternate is not None,
        alternate=args.alternate,
        guest=args.guest,
        verified_prefix=args.verified_prefix,
    )
