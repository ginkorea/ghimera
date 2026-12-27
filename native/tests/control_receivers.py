"""Verify an uncertain native HTTP delivery with an independent receiver database."""

import contextlib
import http.client
import http.server
import json
import os
import signal
import sqlite3
import subprocess
import sys
import threading
import time
from pathlib import Path

from control_resilience import maintenance
from test_service_command import STORE, TARGET, TOKEN, delivery_file, fixture

PAYLOAD = Path(__file__).parent / "fixtures" / "harvest.json"


class Link(http.server.BaseHTTPRequestHandler):
    """Pass requests to the real receiver and interrupt the first reply after commit."""

    def log_message(self, *args):
        pass

    def do_GET(self):
        self.server.reads += 1
        if self.server.unavailable:
            self.send_error(503)
        else:
            self.forward()

    def do_PUT(self):
        self.server.writes += 1
        self.forward()

    def forward(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        with contextlib.closing(
            http.client.HTTPConnection("127.0.0.1", self.server.port, timeout=5)
        ) as conn:
            conn.request(
                self.command, self.path, body, {"Authorization": self.headers["Authorization"]}
            )
            response = conn.getresponse()
            answer = response.read()
        if self.command == "PUT" and response.status == 200:
            self.server.committed.set()
            self.server.release.wait(10)
            self.close_connection = True
            return
        if self.server.mismatch and response.status == 200:
            receipt = json.loads(answer)
            receipt["payload_sha256"] = "0" * 64
            answer = json.dumps(receipt).encode()
        self.send_response(response.status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(answer)))
        self.end_headers()
        self.wfile.write(answer)


def sender_state(cli, root):
    deployment = root / "sender"
    deployment.mkdir(mode=0o700)
    with fixture(cli) as local:
        local.settings()
        with local.running():
            assert local.http("GET", "/health")["jobs"] == 0
        (local.root / "state").rename(deployment / "state")
        for name in ("research", "runs", "out", "authority", "originals"):
            (deployment / name).mkdir(mode=0o700)
        (local.root / "decisions.toml").rename(deployment / "authority/decisions.toml")
    return deployment


def interrupted(cli, f, port, link):
    deployment = sender_state(cli, f.root)
    env = dict(os.environ, GHN_FIXTURE_TOKEN=TOKEN)
    config = f.root / "sender.settings"
    delivery_file(
        config,
        deployment / "delivery",
        f"""[destination]
schema = "ghimera.remote-delivery/1"
endpoint = "http://127.0.0.1:{port}/deliveries"
approved_addresses = ["127.0.0.1"]
allow_plaintext = true
allow_plaintext_credentials = true
authorization = "bearer"
credential_environment_variable = "GHN_FIXTURE_TOKEN"
timeout_seconds = 2.0
max_request_bytes = 1000000
max_response_bytes = 65536
max_header_bytes = 16384
""",
        2,
    )
    config.write_text(
        config.read_text()
        .replace("max_attempts = 5", "max_attempts = 1")
        .replace("claim_seconds = 10.0", "claim_seconds = 3.0")
        .replace("delivery_timeout_seconds = 5.0", "delivery_timeout_seconds = 2.0")
    )

    def command(*args, status=0):
        done = subprocess.run(
            [cli, "delivery", *args, "--config", config], env=env, timeout=10, capture_output=True
        )
        assert TOKEN.encode() not in done.stdout + done.stderr
        assert done.returncode == status, done
        return json.loads(done.stdout)

    command("create")
    key = command("enqueue", PAYLOAD)["delivery_id"]
    old, new, dest = (f.root / name for name in ("before", "after", "restored"))
    digest = maintenance(cli, "bundle", "backup", deployment, old, "--apply")["sha256"]
    restore = ("bundle", "restore", old, dest, digest, "--current", deployment)
    prior = maintenance(cli, *restore)["review_digest"]
    sender = subprocess.Popen(
        [cli, "delivery", "run", "--config", config],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        assert link.committed.wait(8)
        sender.kill()
        output, errors = sender.communicate(timeout=5)
        assert sender.returncode == -signal.SIGKILL and TOKEN.encode() not in output + errors
    finally:
        link.release.set()
        if sender.poll() is None:
            sender.kill()
            sender.wait(timeout=5)
    receipt = f.http("GET", "/deliveries/" + key)
    state = command("status", key)
    assert state["last_failure"] == "uncertain" and state["exhausted"] and state["attempts"] == 1
    command("reconcile", key, status=2)
    assert command("status", key) == state
    time.sleep(3.1)
    link.unavailable = True
    command("reconcile", key, status=2)
    assert command("status", key) == state
    link.unavailable = False
    link.mismatch = True
    command("reconcile", key, status=2)
    assert command("status", key) == state
    link.mismatch = False
    settled = command("reconcile", key)
    assert settled["attempts"] == 1 and settled["acknowledged"] == receipt
    reads = link.reads
    assert command("reconcile", key) == command("enqueue", PAYLOAD) == settled
    # Fencing a newer queue against an older approval must precede publication.
    stale = maintenance(cli, *restore)
    assert stale["refusal"] == "current_state_diverged" and "review_digest" not in stale
    denied = subprocess.run(
        [cli, "maintenance", *restore, "--reconciled", prior, "--apply"], capture_output=True
    )
    assert denied.returncode == 1 and not dest.exists()
    digest = maintenance(cli, "bundle", "backup", deployment, new, "--apply")["sha256"]
    fresh = ("bundle", "restore", new, dest, digest, "--current", deployment)
    current = maintenance(cli, *fresh)["review_digest"]
    assert maintenance(cli, *fresh, "--reconciled", current, "--apply")["applied"]
    deployment.rename(f.root / "fenced")
    dest.rename(deployment)
    assert command("status", key) == command("enqueue", PAYLOAD) == settled
    assert link.writes == 1 and link.reads == reads
    with contextlib.closing(sqlite3.connect(f.root / "results/results.sqlite")) as db:
        assert db.execute("SELECT id FROM results").fetchall() == [(key,)]
    print(json.dumps(dict(puts=link.writes, reads=reads, attempts=1, acknowledged=1)), flush=True)


def trial(binary):
    with fixture(binary) as f, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Link) as link:
        store = (
            '[destination]\nschema = "ghimera.directory-delivery/1"\n'
            f'directory = "{f.root / "results"}"\n{STORE}'
        )
        far = f.root / "receiver.settings"
        delivery_file(far, f.root / "far-queue", store, 1)
        subprocess.run(
            [binary, "delivery", "create", "--config", far], check=True, capture_output=True
        )
        f.settings(
            store.replace("[destination]", "[delivery_destination]")
            + "[delivery_destination.target]\n"
            + TARGET
        )
        with f.running():
            link.reads = link.writes = 0
            link.port = f.port
            link.mismatch = link.unavailable = False
            link.committed = threading.Event()
            link.release = threading.Event()
            thread = threading.Thread(target=link.serve_forever)
            thread.start()
            try:
                interrupted(binary, f, link.server_port, link)
            finally:
                link.shutdown()
                thread.join(timeout=5)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("qualification requires assertions")
    trial(str(Path(sys.argv[1]).resolve()))
