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
        if self.server.offline:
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
                    assert worker.wait(timeout=10) == -signal.SIGKILL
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


if __name__ == "__main__":
    print(json.dumps([s3(sys.argv[1], boundary) for boundary in ("/objects/", "/complete/")]))
