"""Verify interruption, ranged retrieval and offline access against a loopback publisher."""

import fcntl
import json
import os
import resource
import signal
import subprocess
import sys
import threading
from contextlib import contextmanager
from unittest.mock import patch

from artifact_samples import samples, sha
from control_artifacts import configure, idle, launch, replay, site
from control_delegation import approve, read_items, research_fixture, returned
from control_fixtures import request
from test_service_command import Models


@contextmanager
def blocked_file_signal():
    # The child must receive EFBIG during the storage test instead of exiting on SIGXFSZ.
    before = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGXFSZ})
    try:
        yield
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, before)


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
        # A valid ISO BMFF free-space box makes the original larger than both
        # the normal response ceiling and the research command envelope.
        chunk = 8 * 1024 * 1024
        free = chunk * 2
        data = server.video = (
            samples()["video.mp4"] + free.to_bytes(4, "big") + b"free" + bytes(free - 8)
        )
        server.calls = []
        server.change = False
        server.entered, server.go = threading.Event(), threading.Event()
        store = f.root / "originals"
        store.mkdir(mode=0o700)
        source = site(
            "film.mp4",
            "video",
            size=len(data),
            sha256=sha(data),
            chunk_bytes=chunk,
            max_bytes=3 * chunk,
        )
        source["hosts"] = ["localhost.localdomain"]
        source["seeds"][0]["url"] = base.replace("127.0.0.1", "localhost.localdomain") + "/film.mp4"
        catalog, file, options = configure(f, server, base, source)
        catalog["delegations"]["notices"].update(max_requests=3, max_units=3, max_bytes=3 * chunk)
        for profile in ("monitor", "collect"):
            catalog["profiles"][profile]["options"] = dict(
                pace=dict(min_delay_seconds=1, max_delay_seconds=1)
            )
        file.write_text(json.dumps(catalog))
        expected = list(range(0, len(data), chunk))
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
            with blocked_file_signal(), f.running(*options, replay=False) as service:
                idle(f, watch)
                if len(read_items(f.root / "out")) != 1:
                    f.act(watch, "run_now", key="resume")
                    idle(f, watch)
                assert server.calls == [0, chunk, *expected[1:]], server.calls
                original = store / sha(data)
                assert original.read_bytes() == data
                assert len(read_items(f.root / "out")) == 1
                store.chmod(0o755)
                attempts = len(server.calls)
                f.act(watch, "run_now", key="unavailable")
                idle(f, watch)
                assert len(server.calls) == attempts and original.read_bytes() == data
                store.chmod(0o700)
                limit = resource.RLIMIT_FSIZE
                before = resource.prlimit(service.pid, limit)
                route = "collections/" + watch["id"] + "/runs"

                def last_run():
                    return request(f.sock, route + "/" + request(f.sock, route)["items"][-1]["id"])

                try:
                    resource.prlimit(service.pid, limit, (chunk // 2, before[1]))
                    f.act(watch, "run_now", key="confirm-under-limit")
                    idle(f, watch)
                    confirmed = last_run()["receipt"]
                    assert confirmed["items_unchanged"] == 1 and not confirmed["refusals"]
                    assert server.calls[attempts:] == expected
                    assert list(store.iterdir()) == [original]
                    attempts = len(server.calls)
                    # A concurrent reader forces a separate staged write, which must hit EFBIG.
                    with original.open("rb") as reader:
                        fcntl.flock(reader, fcntl.LOCK_SH | fcntl.LOCK_NB)
                        f.act(watch, "run_now", key="storage-limit")
                        idle(f, watch)
                finally:
                    resource.prlimit(service.pid, limit, before)
                failed = last_run()
                assert "artifact_storage_unavailable" in str(failed), failed
                assert server.calls[attempts:] == [0]
                (partial,) = store.glob(".partial-*")
                assert partial.read_bytes() == data[: chunk // 2]
                assert len(read_items(f.root / "out")) == 1 and original.read_bytes() == data
                server.change = True
                f.act(watch, "run_now", key="change")
                idle(f, watch)
                runs = last_run()
                assert "artifact_version_changed" in str(runs), runs
                assert not partial.exists() and original.read_bytes() == data
                server.change = False
                job = launch(f, "collect", "bounded")
                f.reach(job, "completed")
                assert len(read_items(f.root / "state/missions" / job["id"])) == 1
                study = launch(f, "study", "archive", delegation=dict(binding="notices"))
                evidence, _ = returned(f, study)
                assert evidence["usage"]["bytes"] > len(data)
                assert evidence["usage"]["requests"] == len(expected)
                assert len(evidence["records"]) == 1
                assert len(json.dumps(evidence)) < 50000
                assert list(store.iterdir()) == [original]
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
