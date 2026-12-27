"""Compare independent native service installations in the isolated recovery mount."""

# ruff: noqa: E402
import contextlib
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import threading
from pathlib import Path
from unittest.mock import patch

tests = Path(__file__).resolve().parents[1] / "native/tests"
sys.path.insert(0, str(tests))
sys.path.insert(0, str(Path(__file__).parent))
from artifact_samples import packed, samples, sha
from control_artifacts import configure, idle, launch, live_page, site
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request, wait_until
from test_service_command import Models
from verify_install import fill

spec = json.loads((tests / "fixtures/resilience.json").read_text())
film = spec["film"]


class Publisher(Models):
    def do_GET(self):
        server = self.server
        if self.path == "/ports.gz":
            self.send_response(200)
            data = server.export
            self.send_header("Content-Type", "application/gzip")
        elif self.path == "/film.mp4":
            start, end = map(int, self.headers["Range"].removeprefix("bytes=").split("-"))
            server.calls.append(start)
            if len(server.calls) == 2 and server.pressure:
                server.blocked.set()
                assert server.release.wait(15)
            data = server.video[start : end + 1]
            self.send_response(206)
            self.send_header("Content-Type", "video/mp4")
            self.send_header("ETag", film["etag"])
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(server.video)}")
        else:
            return super().do_GET()
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def verify_restore(f, study, evidence):
    root = f.root / "deployment"
    root.mkdir(mode=0o700)
    for name in ("research", "runs", "out", "state", "originals"):
        (f.root / name).rename(root / name)
        (root / name).chmod(0o700)
    authority = root / "authority"
    authority.mkdir(mode=0o700)
    shutil.copy(f.root / "decisions.toml", authority)
    shutil.copyfile(f.root / "names.json", authority / "bindings.json")
    snapshot = f.root / "archive"
    destination = f.root / "restored"

    def maintenance(*args, refused=False):
        r = subprocess.run([f.binary, "maintenance", "bundle", *args], capture_output=True)
        if refused:
            assert r.returncode > 0 and not destination.exists(), r
            return
        assert r.returncode == 0, r.stderr
        return json.loads(r.stdout)

    published = root / "originals" / film["sha256"]
    extra = root / "originals" / (".partial-" + "a" * 64)
    extra.hardlink_to(published)
    review = maintenance("reclaim", root)
    assert review["redundant_partial_files"] == 1 and not review["applied"] and extra.exists()
    assert review["reclaimable_logical_bytes"] == 0
    maintenance("reclaim", root, "bad", "--apply", refused=True)
    assert maintenance("reclaim", root, review["sha256"], "--apply")["applied"]
    assert not extra.exists() and sha(published.read_bytes()) == film["sha256"]
    assert maintenance("reclaim", root)["redundant_partial_files"] == 0
    audit = maintenance("backup", root, snapshot, "--apply")
    assert audit["original_references"] >= 2 and audit["private_objects"] == 1, audit
    digest = audit["sha256"]
    maintenance("verify", snapshot, digest)
    args = ("restore", snapshot, destination, digest, "--current", root)
    preview = maintenance(*args)
    token = preview["review_digest"]
    change = authority / "revoked"
    change.write_text("revocation")
    maintenance(*args, "--reconciled", token, "--apply", refused=True)
    change.unlink()
    body = snapshot / "originals" / film["sha256"]
    body.rename(f.root / "saved")
    maintenance(*args, "--reconciled", token, "--apply", refused=True)
    body.write_bytes(bytes(film["bytes"]))
    maintenance(*args, "--reconciled", token, "--apply", refused=True)
    body.unlink()
    (f.root / "saved").rename(body)
    restored = maintenance(*args, "--reconciled", token, "--apply")
    assert restored["applied"] and restored["checked_batches"] > 0, restored
    assert maintenance("audit", destination)["private_objects"] == 1
    root.rename(f.root / "fenced")
    folder = destination / "research" / (study["run_id"] + ".output")
    with patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(destination / "originals")):
        subprocess.run(
            [
                f.binary,
                "research",
                "--bindings",
                f.root / "names.json",
                "--check",
                folder,
                "--with-records",
                "--journal-directory",
                destination / "runs",
            ],
            check=True,
        )
    assert json.loads((folder / "result.json").read_text())["harvest"]["delegation"] == evidence
    print(json.dumps(audit), flush=True)


def run(binary, pressure):
    chunk = film["offsets"][1]
    rows = spec["imports"][0]["rows"]
    with research_fixture(binary) as (f, server, base):
        server.RequestHandlerClass = Publisher
        server.pressure = pressure
        server.blocked, server.release = threading.Event(), threading.Event()
        server.calls = []
        server.video = (
            samples()["video.mp4"] + (chunk * 2).to_bytes(4, "big") + b"free" + bytes(chunk * 2 - 8)
        )
        assert sha(server.video) == film["sha256"]
        server.export = packed(
            b"".join(
                json.dumps({"id": str(i), "value": f"Port {i}"}).encode() + b"\n"
                for i in range(rows)
            )
        )
        host = "localhost.localdomain"

        def local(name, kind, **kw):
            source = site(name, kind, **kw)
            source["hosts"] = [host]
            source["seeds"][0]["url"] = base.replace("127.0.0.1", host) + "/" + name
            return source

        video = local(
            "film.mp4",
            "video",
            size=len(server.video),
            sha256=sha(server.video),
            chunk_bytes=chunk,
            max_bytes=3 * chunk,
        )
        catalog, file, options = configure(f, server, base, video)
        catalog["delegations"]["notices"].update(max_requests=3, max_units=3, max_bytes=3 * chunk)
        plans = catalog["profiles"]
        catalog["sites"]["bulk"] = dict(
            local("ports.gz", "jsonl", max_objects=rows), max_items_per_run=rows
        )
        plans["bulk"] = dict(plans["collect"], sites=["bulk"])
        plans["film"] = dict(plans["monitor"])
        plans["monitor"] = dict(plans["monitor"], sites=["direct"])
        for name, plan in plans.items():
            if name != "study":
                plan["options"] = dict(pace=dict(min_delay_seconds=1, max_delay_seconds=1))
        file.write_text(json.dumps(catalog))
        store = f.root / "originals"
        store.mkdir(mode=0o700)
        with patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)):
            server.page = live_page("Initial").decode()
            with f.running(*options, replay=False, kill=pressure) as proc:
                approve(f, file, catalog)
                live = launch(f, "monitor", "live", run_now=True)
                idle(f, live)
                job = launch(f, "bulk", "export")
                f.reach(job, "completed")
                video = launch(f, "film", "video", run_now=True)
                if pressure:
                    assert server.blocked.wait(10), server.calls
                    tmp = Path("/tmp")
                    fs = os.statvfs(tmp)
                    assert os.path.ismount(tmp) and fs.f_blocks * fs.f_frsize == 268435456
                    load = tmp / "pressure"
                    with load.open("xb") as fd:
                        os.posix_fallocate(fd.fileno(), 0, fs.f_bavail * fs.f_frsize - chunk // 2)
                    server.release.set()
                    idle(f, video)
                    load.unlink()
                    path = "collections/" + video["id"] + "/runs"
                    run_id = request(f.sock, path)["items"][-1]["id"]
                    failed = request(f.sock, path + "/" + run_id)
                    assert "artifact_storage_full" in str(failed), failed
                    proc.kill()
                    proc.wait(timeout=10)
                else:
                    idle(f, video)
            with f.running(*options, replay=False):
                if pressure:
                    f.act(video, "run_now", key="retry")
                    idle(f, video)
                server.page = live_page("Second").decode()
                f.act(live, "run_now", key="second")
                idle(f, live)
                study = launch(f, "study", "verify", delegation=dict(binding="notices"))
                evidence, _ = returned(f, study)
                assert evidence["usage"]["requests"] == 3
                assert (
                    launch(f, "study", "verify", delegation=dict(binding="notices"))["run_id"]
                    == study["run_id"]
                )
            expected = film["offsets"] * 2
            if pressure:
                expected[1:1] = film["retry_after_interruption"]
            assert server.calls == expected, server.calls
            assert (store / film["sha256"]).read_bytes() == server.video
            output = read_items(f.root / "out")
            versions = sorted((r["title"], r["version"], r["watch"]["body_sha256"]) for r in output)
            assert [(t, v) for t, v, _ in versions] == [
                ("Initial", 1),
                ("Second", 2),
                ("video", 1),
            ], versions
            private = read_items(f.root / "state/missions" / job["id"])
            assert len(private) == rows
            for item in private:
                meta = item["provider_record"]["artifact"]
                assert int(meta["key"]) + 1 == meta["row"] and meta["source_sha256"] == sha(
                    server.export
                )
            assert {r["title"] for r in private} == {f"file#{n + 1}" for n in range(rows)}
            server.shutdown()
            verify_restore(f, study, evidence)
            return versions, sorted((r["title"], r["text"], r["version"]) for r in private)


def full_database(binary):
    with research_fixture(binary) as (f, server, _):
        f.free("one")
        with f.running():
            first = f.mission("one", "prior")
            f.reach(first, "completed")
            f.items(first)
            state = f.root / "state/watch-state.sqlite3"
            with contextlib.closing(sqlite3.connect(state)) as db:
                assert db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone()[0] == 0
            with fill(Path("/tmp"), 268435456):
                response = f.http(
                    "POST",
                    "/v1/configurations",
                    dict(
                        id="pressure", mode="mission", recipe="one", max_requests=40, max_seconds=60
                    ),
                    status=503,
                )
                assert response["error"] == "storage_unavailable", response
            assert f.mission("one", "prior") == first
            f.items(first)
            next_job = f.mission("one", "after")
            f.reach(next_job, "completed")
            f.items(next_job)
        with f.running():
            assert f.mission("one", "after") == next_job
            server.hold = threading.Event()
            job = f.http(
                "POST", "/runs", dict(intent="What happened?", languages=["en"]), status=202
            )
            assert server.waiting.wait(15)
            with fill(Path("/tmp"), 268435456):
                server.hold.set()
                wait_until(
                    lambda: f.http("GET", "/health")["research"],
                    lambda s: s["storage_hold"],
                    timeout=20,
                )
                f.http("POST", "/runs", dict(intent="What happened?", languages=["en"]), status=503)
            assert (
                f.http("GET", "/health")["research"]["admission"] == "restore_storage_then_restart"
            )
            assert f.mission("one", "prior") == first
        with f.running():
            held = wait_until(
                lambda: f.http("GET", "/runs/" + job["run_id"]),
                lambda row: row["phase"] in ("completed", "failed", "held"),
                timeout=30,
            )
            print(held["phase"], held.get("recovery_hold"), held.get("failure"), flush=True)
            assert held["phase"] == "held", held["phase"]
            assert not f.http("GET", "/health")["research"]["storage_hold"]
            f.items(first)
            f.items(next_job)
        print(
            "Full WAL and research volume recovered without losing admitted identities", flush=True
        )


if __name__ == "__main__":
    full_database(sys.argv[1])
    if "--db-only" in sys.argv:
        raise SystemExit
    assert run(sys.argv[1], False) == run(sys.argv[1], True)
    print("Recovered exact mixed inventory after ENOSPC, SIGKILL and relocation")
