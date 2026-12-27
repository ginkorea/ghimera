"""Verify interruption, ranged retrieval and offline access against a loopback publisher."""

import json
import os
import subprocess
import sys
import threading
from unittest.mock import patch

from artifact_samples import samples, sha
from control_artifacts import configure, idle, launch, replay, site
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request
from test_service_command import Models


class Publisher(Models):
    def do_GET(self):
        if self.path != "/film.mp4":
            return super().do_GET()
        source = self.server
        data = source.video
        first, last = map(int, self.headers["Range"].removeprefix("bytes=").split("-"))
        source.calls.append(first)
        if len(source.calls) == 2:
            source.entered.set()
            source.go.wait(timeout=20)
            return
        self.send_response(206)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Content-Range", f"bytes {first}-{last}/{len(data)}")
        self.send_header("ETag", '"edited"' if source.change and first else '"movie"')
        self.send_header("Content-Length", str(last - first + 1))
        self.end_headers()
        self.wfile.write(data[first : last + 1])


def run(binary):
    with research_fixture(binary) as (f, server, base):
        server.RequestHandlerClass = Publisher
        data = server.video = samples()["video.mp4"]
        server.calls = []
        server.change = False
        server.entered, server.go = threading.Event(), threading.Event()
        store = f.root / "originals"
        store.mkdir(mode=0o700)
        source = site("film.mp4", "video", size=len(data), sha256=sha(data), chunk_bytes=512)
        source["hosts"] = ["localhost.localdomain"]
        source["seeds"][0]["url"] = base.replace("127.0.0.1", "localhost.localdomain") + "/film.mp4"
        catalog, file, options = configure(f, server, base, source)
        for profile in ("monitor", "collect"):
            catalog["profiles"][profile]["options"] = dict(
                pace=dict(min_delay_seconds=1, max_delay_seconds=1)
            )
        file.write_text(json.dumps(catalog))
        expected = list(range(0, len(data), 512))
        with patch.dict(os.environ, GHIMERA_ARTIFACT_STORE=str(store)):
            with f.running(*options, replay=False, kill=True) as proc:
                approve(f, file, catalog)
                watch = launch(f, "monitor", "watch", run_now=True)
                if not server.entered.wait(8):
                    raise AssertionError(
                        (server.calls, request(f.sock, "collections/" + watch["id"] + "/runs"))
                    )
                proc.kill()
                proc.wait(timeout=5)
                server.go.set()
            with f.running(*options, replay=False):
                idle(f, watch)
                if len(read_items(f.root / "out")) != 1:
                    f.act(watch, "run_now", key="resume")
                    idle(f, watch)
                assert server.calls == [0, 512, *expected[1:]], server.calls
                original = store / sha(data)
                assert original.read_bytes() == data
                assert len(read_items(f.root / "out")) == 1
                server.change = True
                f.act(watch, "run_now", key="change")
                idle(f, watch)
                runs = request(f.sock, "collections/" + watch["id"] + "/runs")
                runs = request(
                    f.sock, "collections/" + watch["id"] + "/runs/" + runs["items"][-1]["id"]
                )
                assert "artifact_version_changed" in str(runs), runs
                server.change = False
                job = launch(f, "collect", "bounded")
                f.reach(job, "completed")
                assert len(read_items(f.root / "state/missions" / job["id"])) == 1
                study = launch(f, "study", "archive", delegation=dict(binding="notices"))
                evidence, _ = returned(f, study)
                assert evidence["usage"]["bytes"] > len(data)
                assert evidence["usage"]["requests"] == len(expected)
                assert len(evidence["records"]) == 1
            calls = len(server.calls)
            replay(f, study["run_id"])
            original.write_bytes(bytes(len(data)))
            try:
                replay(f, study["run_id"])
            except subprocess.CalledProcessError:
                pass
            else:
                raise AssertionError("corrupt object accepted")
            assert len(server.calls) == calls
            print("ranges, resume and offline reference", len(data), server.calls)


if __name__ == "__main__":
    run(sys.argv[1])
