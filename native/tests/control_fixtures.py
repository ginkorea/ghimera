"""Shared local socket, process and fixture helpers for native API replay tests."""

import contextlib
import http.client
import json
import socket
import subprocess
import time
from pathlib import Path


class UnixConnection(http.client.HTTPConnection):
    def __init__(self, path):
        super().__init__("localhost", timeout=3)
        self.path = path

    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(self.timeout)
        self.sock.connect(str(self.path))


def press_office(root):
    """A deployment's own official source, which the collector knows from its names file only."""
    path = Path(root) / "names.conf"
    path.write_text('schema = "ghimera.names/1"\nofficial_sources = ["press_office"]\n')
    return "--names", str(path)


def request(path, route, payload=None, status=200):
    with contextlib.closing(UnixConnection(path)) as conn:
        if payload is None:
            conn.request("GET", f"/v1/{route}")
        else:
            conn.request(
                "POST",
                f"/v1/{route}",
                json.dumps(payload),
                {"Content-Type": "application/json"},
            )
        reply = conn.getresponse()
        body = json.load(reply)
        assert reply.status == status, (reply.status, status, body)
        return body


def wait_until(get_value, accepted, *, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            value = get_value()
        except (FileNotFoundError, ConnectionRefusedError):
            time.sleep(0.05)
            continue
        if accepted(value):
            return value
        time.sleep(0.05)
    raise AssertionError("collector did not reach the expected state")


@contextlib.contextmanager
def service(command, path, *, expected_returncode=0):
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        wait_until(lambda: request(path, "capabilities"), lambda value: bool(value["api"]))
        yield proc
    finally:
        if proc.poll() is None:
            proc.terminate()
        try:
            output, errors = proc.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            output, errors = proc.communicate()
        assert proc.returncode == expected_returncode, (output.decode(), errors.decode())
