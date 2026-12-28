"""Conditional S3 writes with a real native publisher and a disposable loopback target."""

import contextlib
import hashlib
import http.server
import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
from collections import Counter
from pathlib import Path

import test_watch_command as watches
from portable_trial import deliver, enable, policy, watch_grant

ENV = dict(
    os.environ,
    AWS_ACCESS_KEY_ID="synthetic-access",
    AWS_SECRET_ACCESS_KEY="synthetic-secret",
    AWS_SESSION_TOKEN="synthetic-session",
    NO_PROXY="127.0.0.1",
    no_proxy="127.0.0.1",
)


class Target(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def response(self, code, data=b""):
        if self.command == "GET":
            self.server.read_status[code] += 1
            self.server.read_bytes[code] += len(data)
        self.send_response(code)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def path_on_disk(self):
        assert self.path.startswith("/bucket/fixed/portable/v1/node/remote/")
        assert "?" not in self.path and ".." not in self.path
        assert self.headers["Authorization"].startswith(
            "AWS4-HMAC-SHA256 Credential=synthetic-access/"
        )
        assert self.headers["x-amz-security-token"] == "synthetic-session"
        return self.server.root / self.path.lstrip("/")

    def do_GET(self):
        path = self.path_on_disk()
        self.server.gets[self.path] += 1
        if self.server.offline:
            self.response(503)
        elif not path.exists():
            self.response(404, b"NoSuchKey")
        else:
            self.response(200, path.read_bytes())

    def do_PUT(self):
        path = self.path_on_disk()
        assert self.headers["If-None-Match"] == "*"
        data = self.rfile.read(int(self.headers["Content-Length"]))
        assert self.headers["x-amz-content-sha256"] == hashlib.sha256(data).hexdigest()
        self.server.puts[self.path] += 1
        self.server.put_bytes[self.path] += len(data)
        if self.server.offline or self.server.reject_writes:
            return self.response(503)
        if path.exists():
            return self.response(412)
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("xb") as fp:
            fp.write(data)
            fp.flush()
            os.fsync(fp.fileno())
        if self.server.pause in self.path:
            self.server.committed.set()
            self.server.release.wait(15)
            self.close_connection = True
            return
        self.response(200)


@contextlib.contextmanager
def receiver(root):
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Target) as server:
        server.root = root
        server.gets = Counter()
        server.puts = Counter()
        server.read_status = Counter()
        server.read_bytes = Counter()
        server.put_bytes = Counter()
        server.committed = threading.Event()
        server.release = threading.Event()
        server.pause = "/complete/"
        server.offline = False
        server.reject_writes = False
        background = threading.Thread(target=server.serve_forever)
        background.start()
        try:
            yield server
        finally:
            server.release.set()
            server.shutdown()
            background.join(10)


def target(server):
    return dict(
        id="remote",
        bucket="bucket",
        region="local",
        prefix="fixed/",
        endpoint=f"http://127.0.0.1:{server.server_port}",
    )


def send(binary, action, config, *args, code=0, env=ENV):
    done = subprocess.run(
        [binary, "publish", action, config, *args], timeout=30, capture_output=True, env=env
    )
    assert done.returncode == code, done
    assert b"synthetic-" not in done.stdout + done.stderr
    return json.loads(done.stdout)


def s3(binary, boundary):
    watches.BINARY = binary
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        with receiver(root) as service, watches.bench() as b:
            service.pause = boundary
            recipe = b.watch("harbour")
            config = enable(
                b,
                policy(
                    b.root,
                    "node",
                    [target(service)],
                    [watch_grant(b, recipe, "remote")],
                    poll_seconds=1,
                    retry_seconds=1,
                ),
            )
            delivery = deliver(b, config, recipe, "first", "X")
            with subprocess.Popen(
                [binary, "publish", "serve", config], env=ENV, stdout=subprocess.PIPE
            ) as worker:
                try:
                    assert service.committed.wait(10)
                    report = send(binary, "status", config)
                    assert report["publication"]["states"] == {"sending": 1}
                    assert send(binary, "run", config, code=1)["reason"] == "publisher_busy"
                    worker.send_signal(signal.SIGKILL)
                    # The image launcher can exit first. Hold the lost reply until the
                    # publisher also closes its inherited pipe and releases the lease.
                    output, _ = worker.communicate(timeout=10)
                    assert worker.returncode == -signal.SIGKILL and not output
                    interrupted = send(binary, "status", config)
                    assert interrupted["publication"]["states"] == {"sending": 1}
                finally:
                    service.release.set()
                    if worker.poll() is None:
                        worker.kill()
            service.pause = "/none/"
            service.offline = True
            report = send(binary, "run", config, code=1)
            assert report["publication"]["states"] == {"uncertain": 1}
            assert report["publication"]["retry_at"] > 0
            service.offline = False
            retry = send(binary, "reconcile", config, delivery)
            assert retry["verified"] == 1 and retry["publication"]["pending"] == 0
            assert len(service.puts) == 4 and set(service.puts.values()) == {1}, service.puts
            assert set(service.puts) <= set(service.gets)
            assert not send(binary, "run", config)["verified"]
            stream = root / "bucket/fixed/portable/v1/node/remote"
            path = next((stream / "objects").glob("*/*"))
            original = path.read_bytes()
            path.write_bytes(b"?" * len(original))
            damaged = send(binary, "reconcile", config, delivery, code=1)
            assert damaged["publication"]["oldest"][0]["reason"] == "recipient_conflict"
            path.write_bytes(original)
            send(binary, "reconcile", config, delivery)
            assert sum(service.puts.values()) == 4
        (report,) = b.call("publish", "verify", stream)
        assert report["records"] == report["originals"] == 1
        lengths = {
            "/" + file.relative_to(root).as_posix(): file.stat().st_size
            for file in stream.rglob("*")
            if file.is_file()
        }
        assert lengths == service.put_bytes
        assert service.read_status.total() == service.gets.total()
        assert service.read_status[503] and service.read_status[404]
        assert service.read_bytes[200] >= sum(lengths.values())
        return dict(
            boundary=boundary,
            puts=sum(service.puts.values()),
            reads=sum(service.gets.values()),
            duplicate_puts=0,
            originals=report["originals"],
            uploaded_body_bytes=service.put_bytes.total(),
            readback_body_bytes=service.read_bytes[200],
            error_body_bytes=service.read_bytes.total() - service.read_bytes[200],
            read_status=service.read_status,
        )


def offline_batch(binary, *, reject_write):
    watches.BINARY = binary
    with (
        tempfile.TemporaryDirectory() as remote,
        tempfile.TemporaryDirectory() as local,
        receiver(Path(remote)) as server,
        watches.bench() as b,
    ):
        first = b.watch("remote-source")
        second = b.watch("local-source", path="/b")
        config = enable(
            b,
            policy(
                b.root,
                "node",
                [target(server), dict(id="news", directory=local, prefix="approved/")],
                [watch_grant(b, first, "remote"), watch_grant(b, second)],
                retry_seconds=60,
            ),
        )
        server.pause = "/none/"
        server.offline = not reject_write
        server.reject_writes = reject_write
        ids = [deliver(b, config, first, f"edit-{i}", f"edition {i}") for i in range(12)]
        other = deliver(b, config, second, "independent", "local", "https://one.test/b")
        first_pass = send(binary, "run", config, code=1)
        queue = first_pass["publication"]
        assert first_pass["verified"] == first_pass["unresolved"] == 1
        assert queue["pending"] == len(ids) and queue["retry_at"] > 0
        assert queue["last_verified"]["delivery_id"] == other
        assert queue["states"] == {"uncertain": 1, "queued": len(ids) - 1}
        failure = next(row for row in queue["oldest"] if row["status"] == "uncertain")
        assert failure["delivery_id"] == ids[0]
        assert failure["reason"] == ("store_failed" if reject_write else "readback_failed")
        # A new process must respect the same destination's outstanding deadline.
        assert send(binary, "run", config)["publication"]["states"] == queue["states"]
        failed = server.puts.total() if reject_write else server.read_status[503]
        assert failed == 1
        before = server.puts.copy()
        server.reject_writes = server.offline = False
        assert send(binary, "reconcile", config, ids[0])["verified"] == 1
        drain = send(binary, "run", config)
        assert drain["verified"] == len(ids) - 1 and drain["publication"]["queues_empty"]
        assert set((server.puts - before).values()) == {1}
        (received,) = b.call(
            "publish", "verify", Path(remote) / "bucket/fixed/portable/v1/node/remote"
        )
        assert received["records"] == received["originals"] == received["deliveries"] == len(ids)
        (received,) = b.call("publish", "verify", Path(local) / "approved/portable/v1/node/news")
        assert received["records"] == received["originals"] == received["deliveries"] == 1


if __name__ == "__main__":
    for reject_write in (False, True):
        offline_batch(sys.argv[1], reject_write=reject_write)
    print(json.dumps([s3(sys.argv[1], boundary) for boundary in ("/objects/", "/complete/")]))
