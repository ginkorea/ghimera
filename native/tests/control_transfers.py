"""Crash native range transfers and verify byte identity against an independent publisher."""

import argparse
import contextlib
import json
import os
import signal
import sqlite3
from pathlib import Path
from unittest.mock import patch

from artifact_samples import samples, sha
from control_artifacts import configure, idle, launch, site
from control_delegation import read_items, research_fixture
from control_fixtures import request
from control_resilience import fenced, maintenance, refused
from test_service_command import Models

FILM = json.loads((Path(__file__).parent / "fixtures/resilience.json").read_bytes())["film"]
CHUNK = FILM["offsets"][1]


class Publisher(Models):
    def do_GET(self):
        if self.path != "/film.mp4":
            return super().do_GET()
        f = self.server
        lo, hi = map(int, self.headers["Range"].removeprefix("bytes=").split("-"))
        f.calls.append(lo)
        assert lo in FILM["offsets"] and hi == min(lo + CHUNK, len(f.video)) - 1
        self.send_response(200 if f.ignore else 206)
        self.send_header("ETag", f.etag)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Content-Range", f"bytes {lo}-{hi}/{len(f.video)}")
        self.send_header("Content-Length", str(hi - lo + 1))
        self.end_headers()
        self.wfile.write(f.video[lo : hi + 1])


def checkpoint(f):
    with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
        entries = db.execute(
            "SELECT value FROM native_control WHERE kind='artifact-download'"
        ).fetchall()
        assert len(entries) <= 1
        return json.loads(entries[0][0]) if entries else None


def restore_prefix(f, binary, *, published=False):
    with fenced(f) as root:
        bundle, dest = f.root / "archive", f.root / "recovery"
        backup = maintenance(binary, "bundle", "backup", root, bundle, "--apply")
        assert backup["partial_transfers"] == backup["partial_files"] == 1
        sealed = maintenance(binary, "bundle", "verify", bundle, backup["sha256"])
        assert sealed["partial_files"] == 1 and "partial_transfers" not in sealed
        preview = maintenance(binary, "bundle", "reclaim", root)
        assert preview["retained_partial_files"] == 1
        (partial,) = (root / "originals").glob(".partial-*")
        content = partial.read_bytes()
        if published:
            assert partial.samefile(root / "originals" / FILM["sha256"])
        else:
            partial.write_bytes(bytes([content[0] ^ 1]) + content[1:])
            refused(binary, "audit", root)
            partial.write_bytes(content)
        args = ("bundle", "restore", bundle, dest, backup["sha256"], "--current", root)
        token = maintenance(binary, *args)["review_digest"]
        assert (
            maintenance(binary, *args, "--reconciled", token, "--apply")["partial_transfers"] == 1
        )
        assert maintenance(binary, "bundle", "audit", dest)["partial_transfers"] == 1
        assert (dest / "originals" / partial.name).read_bytes() == content
        root.rename(f.root / "before")
        dest.rename(root)
        return backup, preview


def receipt(f, watch):
    path = "collections/" + watch["id"] + "/runs"
    last = request(f.sock, path)["items"][-1]["id"]
    return request(f.sock, path + "/" + last)["receipt"]


def film_source(f, server, base):
    server.video = (
        samples()["video.mp4"] + (2 * CHUNK).to_bytes(4, "big") + b"free" + bytes(2 * CHUNK - 8)
    )
    assert sha(server.video) == FILM["sha256"]
    server.calls, server.etag, server.ignore = [], FILM["etag"], False
    film = site(
        "film.mp4",
        "video",
        sha256=FILM["sha256"],
        size=len(server.video),
        chunk_bytes=CHUNK,
        max_bytes=3 * CHUNK,
    )
    film["hosts"] = ["localhost.localdomain"]
    film["seeds"][0]["url"] = base.replace("127.0.0.1", "localhost.localdomain") + "/film.mp4"
    catalog, file, options = configure(f, server, base, film)
    catalog["delegations"]["notices"].update(max_requests=3, max_units=3, max_bytes=3 * CHUNK)
    for profile in ("monitor", "collect"):
        catalog["profiles"][profile]["options"] = dict(
            pace=dict(min_delay_seconds=1, max_delay_seconds=1)
        )
    file.write_text(json.dumps(catalog))
    store = f.root / "originals"
    store.mkdir(mode=0o700)
    return catalog, file, options, store


def trial(binary, injected, point):
    with research_fixture(injected) as (f, server, base):
        server.RequestHandlerClass = Publisher
        _, _, options, store = film_source(f, server, base)
        published = store / FILM["sha256"]
        with patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)):
            variation = point in ("substitute", "expired", "ignored")
            target = "after-checkpoint" if variation else point
            if point == "stale-final":
                target = "after-original"
            with (
                patch.dict(os.environ, GHN_FAULT=target),
                f.running(*options, replay=False) as proc,
            ):
                watch = launch(f, "monitor", "watch", run_now=True)
                if target == "quota-original":
                    idle(f, watch)
                    assert "artifact_storage_quota" in str(receipt(f, watch)["refusals"])
                else:
                    assert proc.wait(timeout=30) == -signal.SIGKILL
            assert not read_items(f.root / "out")
            assert published.exists() == (target == "after-original")
            prefix = checkpoint(f)
            offsets = FILM["offsets"]
            publication = target in ("before-original", "after-original")
            expected = offsets.copy() if publication else [0]
            assert server.calls == expected
            (part,) = store.glob(".partial-*")
            if publication:
                assert prefix["offset"] == offsets[-1] and prefix["etag"] == FILM["etag"]
                if point == "stale-final":
                    assert part.samefile(published)
                    trusted = server.video
                    server.video = trusted[:-1] + bytes([trusted[-1] ^ 1])
            elif target == "after-checkpoint":
                assert prefix["offset"] == CHUNK and prefix["etag"] == FILM["etag"]
                assert prefix["prefix"] == sha(sha(server.video[:CHUNK]).encode())
                if point == "after-checkpoint":
                    restore_prefix(f, binary)
                if point == "substitute":
                    part.write_bytes(bytes(CHUNK))
                if point == "expired":
                    server.etag = '"new-version"'
                server.ignore = point == "ignored"
            else:
                assert prefix is None
            f.binary = binary
            with f.running(*options, replay=False):
                idle(f, watch)
                if len(server.calls) == len(expected):
                    f.act(watch, "run_now", key="resume")
                    idle(f, watch)
                if point == "stale-final":
                    expected.append(offsets[-1])
                    assert server.calls == expected and not read_items(f.root / "out")
                    assert "artifact_digest_mismatch" in str(receipt(f, watch)["refusals"])
                    assert published.read_bytes() == trusted
                    server.video = trusted
                    f.act(watch, "run_now", key="trusted")
                    idle(f, watch)
                if point in ("expired", "ignored"):
                    expected.append(CHUNK)
                    assert server.calls == expected and not read_items(f.root / "out")
                    reason = (
                        "artifact_version_changed"
                        if point == "expired"
                        else "artifact_range_mismatch"
                    )
                    assert reason in str(receipt(f, watch)["refusals"]), receipt(f, watch)[
                        "refusals"
                    ]
                    server.etag = FILM["etag"]
                    server.ignore = False
                    f.act(watch, "run_now", key="reviewed")
                    idle(f, watch)
                if point == "substitute":
                    assert "artifact_checkpoint_discarded" in str(receipt(f, watch))
                first = 1 if point in ("after-checkpoint", "ignored") else 0
                if publication and point != "stale-final":
                    first = len(offsets) - 1
                expected.extend(offsets[first:])
                assert server.calls == expected, (point, server.calls, expected)
                (record,) = read_items(f.root / "out")
                assert (
                    record["version"] == 1
                    and record["provider_record"]["artifact"]["sha256"] == FILM["sha256"]
                )
            assert checkpoint(f) is None and not list(store.glob(".partial-*"))
            assert published.read_bytes() == server.video
            assert maintenance(binary, "audit", f.root / "state")["pending_deliveries"] == 0
            print(
                json.dumps(dict(point=point, ranges=server.calls, originals=1, records=1)),
                flush=True,
            )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("instrumented", type=Path)
    parser.add_argument("cases", nargs="*")
    args = parser.parse_args()
    if not __debug__:
        parser.error("qualification requires assertions")
    edges = [
        prefix + kind
        for kind in ("append", "flush", "checkpoint", "original")
        for prefix in ("before-", "after-")
    ]
    for case in args.cases or [
        *edges,
        "quota-original",
        "substitute",
        "expired",
        "ignored",
        "stale-final",
    ]:
        trial(str(args.binary.resolve()), str(args.instrumented.resolve()), case)
