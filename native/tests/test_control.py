"""Local acquisition API test using only synthetic replay traffic."""

import contextlib
from datetime import datetime, timedelta, timezone
import errno
import fcntl
import gzip
import hashlib
import http.client
import json
import os
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from unittest.mock import patch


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


def test_lease_precedes_sqlite(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        state = root / "state"
        state.mkdir(mode=0o700)
        (root / "index.jsonl").write_text("")
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "lease-fixture"
sources = ["calendar"]
hosts = ["venue.test"]
decision = "collect"
robots = "obey"
''')
        sock = root / "api.sock"
        command = [binary, "api", "--socket", str(sock), "--state", str(state), "--out", str(root / "out"),
                   "--specs", str(root), "--decisions", str(root / "decisions.toml"), "--replay", str(root),
                   "--allow-sources", "calendar"]

        def refused():
            result = subprocess.run(command, capture_output=True, text=True, timeout=3)
            assert result.returncode == 1
            assert "native writer already active" in result.stdout + result.stderr, (result.stdout, result.stderr)

        with (state / "native-writer.lock").open("ab") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            refused()
            assert not list(state.glob("watch-state.sqlite3*"))

        with service(command, sock):
            refused()
            assert request(sock, "metrics")["runs"] == {"queued": 0, "running": 0}
        assert (state / "watch-state.sqlite3").is_file()


def main(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "collector.sock"
        recipes = root / "recipes"
        recipes.mkdir()
        (recipes / "demo.toml").write_text("""schema = "ghimera.watch/1"
watch_id = "demo"
title = "Example discovery"
record_source = "forum_web"
schedule = "*/10 * * * *"

[[sites]]
site_id = "discussion"
hosts = ["example.test"]
seeds = [{ url = "https://example.test/", kind = "list" }]
follow = ["^https://example[.]test/article$"]

[sites.extraction]
title = ["h1"]
body = ["article"]
""")
        (recipes / "calendar.toml").write_text("""schema = "ghimera.watch/1"
watch_id = "calendar"
title = "Example calendar"
record_source = "calendar"
schedule = "*/10 * * * *"

[[sites]]
site_id = "events"
hosts = ["example.test"]
item_kind = "meeting_calendar"
[[sites.seeds]]
url = "https://example.test/agenda"
kind = "records"
[sites.seeds.records]
path = "data.events"
id = "{id}"
title = "{title}"
event_start = "day"
""")
        (recipes / "archive.toml").write_text("""schema = "ghimera.watch/1"
watch_id = "archive"
title = "Archive discovery"
record_source = "outlet_fetch"
schedule = "*/10 * * * *"

[[sites]]
site_id = "archive"
hosts = ["example.test"]
follow = ["^https://example[.]test/archive/"]
[[sites.seeds]]
url = "https://example.test/pointer"
kind = "index"
index_pointer_pattern = "[.]zip$"
index_url_column = 1
""")
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"

[[decision]]
id = "test.discussion"
sources = ["forum_web", "calendar", "outlet_fetch"]
hosts = ["example.test"]
decision = "collect"
robots = "obey"
""")
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (bodies / "article").write_text("<article><h1>Example title</h1><p>Original evidence.</p></article>")
        (bodies / "agenda").write_text('{"data":{"events":[{"id":17,"title":"Meeting day","day":20270105}]}}')
        (bodies / "index").write_text('<a href="/article">An example article</a>')
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "empty").write_bytes(b"")
        (bodies / "pointer").write_text("checksum https://example.test/latest.zip\n")
        archive = bodies / "latest.zip"
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED) as index:
            index.writestr("folder/", "")
            index.writestr("part-one.tsv", "1\thttps://example.test/archive/1\n")
            index.writestr("part-two.tsv", "2\thttps://example.test/archive/2\r\n")
        responses = [
            ("/robots.txt", "robots", "text/plain"),
            ("/", "index", "text/html"),
            ("/article", "article", "text/html"),
            ("/agenda", "agenda", "application/json"),
            ("/pointer", "pointer", "text/plain"),
            ("/latest.zip", "latest.zip", "application/zip"),
            ("/archive/1", "article", "text/html"),
            ("/archive/2", "article", "text/html"),
        ]
        (replay / "index.jsonl").write_text(
            "\n".join(
                json.dumps(
                    {
                        "url": f"https://example.test{path}",
                        "status": 200,
                        "body": body,
                        "headers": {"content-type": mime},
                    }
                )
                for path, body, mime in responses
            ) + "\n" + json.dumps({"url": "https://example.test/unchanged", "status": 304,
                                   "body": "empty", "headers": {"etag": 'W/"original"'}})
        )
        worker = root / "worker.py"
        worker.write_text("""import json
import sys

for line in sys.stdin:
    request = json.loads(line)
    answer = {"schema": request["schema"], "id": request["id"], "ok": True}
    if request["op"] == "hello":
        answer["ops"] = ["hello", "detect_language"]
    else:
        answer["language"] = "en"
    print(json.dumps(answer), flush=True)
""")
        command = [
            binary, "api", "--socket", str(sock), "--state", str(root / "state"),
            "--out", str(root / "out"), "--decisions", str(decisions),
            "--allow-sources", "forum_web,calendar,outlet_fetch", "--specs", str(recipes), "--replay", str(replay),
            "--worker", f"{sys.executable} {worker}",
        ]
        with service(command, sock):
            assert request(sock, "capabilities")["worker_operations"] == ["hello", "detect_language"]
            mission = request(sock, "configurations", {
                "id": "bounded", "mode": "mission", "recipe": "demo",
                "max_requests": 10, "max_seconds": 30,
            }, 201)
            standing = request(sock, "configurations", {
                "id": "standing", "mode": "standing", "recipe": "demo",
            }, 201)
            assert len(request(sock, "configurations")["items"]) == 2
            assert request(sock, f"configurations/bounded/revisions/{mission['revision']}") == mission

            start = {
                "configuration_id": "bounded", "revision": mission["revision"],
                "idempotency_key": "mission-start",
            }
            collected = request(sock, "collections", start, 202)
            assert request(sock, "collections", start, 202) == collected
            request(sock, "collections", {**start, "configuration_id": "other"}, 409)
            mission_id = collected["id"]
            wait_until(lambda: request(sock, f"collections/{mission_id}"),
                       lambda value: value["state"] == "completed")
            run = request(sock, f"collections/{mission_id}/runs")["items"][0]
            report = request(sock, f"collections/{mission_id}/runs/{run['id']}")["receipt"]
            assert report["feed"]["written"] == 1, report
            assert list((root / "state" / "missions" / mission_id).rglob("*.items.jsonl.gz"))
            assert not list((root / "out").rglob("*.items.jsonl.gz"))

            planner = request(sock, "collections", {
                **start, "idempotency_key": "planner-start", "await_rounds": True,
            }, 202)
            planner_url = f"collections/{planner['id']}"
            wait_until(lambda: request(sock, planner_url), lambda value: value["state"] == "awaiting_round")
            round_request = {
                "round_id": "round-2",
                "leads": [{
                    "site_id": "discussion",
                    "url": "https://example.test/article",
                }],
            }
            accepted = request(sock, f"{planner_url}/rounds", round_request, 202)
            assert request(sock, f"{planner_url}/rounds", round_request, 202) == accepted
            wait_until(lambda: request(sock, planner_url), lambda value: value["state"] == "awaiting_round")
            request(sock, f"{planner_url}/rounds", {
                "round_id": "outside",
                "leads": [{"site_id": "discussion", "url": "https://example.org/outside"}],
            }, 403)
            completed = request(sock, f"{planner_url}/actions", {
                "action": "complete", "idempotency_key": "complete",
            }, 202)
            assert completed["state"] == "completed"
            assert len(request(sock, f"{planner_url}/runs")["items"]) == 2

            request(sock, "collections", {
                **start, "idempotency_key": "invalid-defer", "defer_initial_run": True,
            }, 400)
            deferred_start = {
                **start, "idempotency_key": "deferred-start",
                "defer_initial_run": True, "await_rounds": True,
            }
            deferred = request(sock, "collections", deferred_start, 202)
            deferred_url = f"collections/{deferred['id']}"
            assert deferred["state"] == "awaiting_round"
            assert request(sock, f"{deferred_url}/runs")["items"] == []
            assert not (root / "state" / "missions" / deferred["id"]).exists()

            assert request(sock, "capabilities")["conditional_original_response"]
            conditional = request(sock, "collections", {**deferred_start, "idempotency_key": "conditional-start"}, 202)
            conditional_url = f"collections/{conditional['id']}"
            revalidation_route = f"{conditional_url}/capture-revalidation"
            assert request(sock, "capabilities")["capture_revalidation_history"]
            capture = {"max_bytes": 4096, "max_seconds": 8, "response_only": True,
                       "if_none_match": 'W/"original"', "if_modified_since": "Wed, 09 Dec 2026 09:00:00 GMT"}
            capture_round = {"round_id": "validation", "capture": capture,
                             "leads": [{"site_id": "discussion", "url": "https://example.test/unchanged"}]}
            lead, = capture_round["leads"]
            assert request(sock, revalidation_route, lead) == {"revalidated": False}
            for invalid in ({"response_only": False}, {"if_none_match": "etag\r\nAccept: image/png"},
                            {"if_modified_since": "x" * 4097}, {"if_none_match": 42}):
                response = request(sock, f"{conditional_url}/rounds",
                                   {**capture_round, "capture": {**capture, **invalid}}, 400)
                assert response["error"] == "invalid_capture", response
            accepted = request(sock, f"{conditional_url}/rounds", capture_round, 202)
            assert request(sock, f"{conditional_url}/rounds", capture_round, 202) == accepted
            request(sock, f"{conditional_url}/rounds", {**capture_round, "capture": {**capture, "if_none_match": '"edit"'}}, 409)
            captured = wait_until(lambda: request(sock, f"{conditional_url}/runs/{accepted['id']}"),
                                  lambda run: run["state"] == "completed")["receipt"]["original_response"]
            assert captured["status"] == 304 and captured["sha256"] == hashlib.sha256(b"").hexdigest()
            assert captured["headers"] == [["etag", 'W/"original"']]
            assert request(sock, revalidation_route, lead) == {"revalidated": True}
            assert request(sock, revalidation_route, {**lead, "site_id": "other"}) == {"revalidated": False}
            assert request(sock, revalidation_route, {**lead, "url": lead["url"] + "?other"}) == {"revalidated": False}
            assert request(sock, f"{deferred_url}/capture-revalidation", lead) == {"revalidated": False}
            custody = root / "state" / "missions" / conditional["id"]
            assert (custody / captured["key"]).read_bytes() == b""
            assert not list(custody.rglob("*.items.jsonl.gz"))

            assert request(sock, "capabilities")["recover_unobserved_captures"]
            request(sock, f"{conditional_url}/runs/{accepted['id']}/observed", {}, 409)
            recoverable = {**capture_round, "round_id": "recoverable", "recover_unobserved": True}
            started_observation = request(sock, f"{conditional_url}/rounds", recoverable, 202)
            recovered = {**recoverable, "round_id": "after-restart", "capture": {**capture, "max_seconds": 5}}
            outcome = request(sock, f"{conditional_url}/rounds", recovered, 202)
            assert outcome["id"] == started_observation["id"] and "receipt" not in outcome
            run_route = f"{conditional_url}/runs/{outcome['id']}"
            wait_until(lambda: request(sock, run_route), lambda run: run["state"] == "completed")
            assert request(sock, f"{run_route}/observed", {}) == {"observed": True}
            assert request(sock, f"{run_route}/observed", {}) == {"observed": True}
            retry = {**recovered, "capture": {**capture, "max_bytes": 2048, "max_seconds": 2}}
            assert request(sock, f"{conditional_url}/rounds", retry, 202)["id"] == outcome["id"]
            again = request(sock, f"{conditional_url}/rounds", {**recoverable, "round_id": "next-observation"}, 202)
            assert again["id"] != outcome["id"]
            wait_until(lambda: request(sock, f"{conditional_url}/runs/{again['id']}"),
                       lambda run: run["state"] == "completed")
            request(sock, f"{conditional_url}/actions", {"action": "complete", "idempotency_key": "finish"}, 202)

            watched = request(sock, "collections", {
                "configuration_id": "standing", "revision": standing["revision"],
                "idempotency_key": "standing-start", "run_now": True,
            }, 202)
            watch_id = watched["id"]
            watch = f"collections/{watch_id}"
            wait_until(lambda: request(sock, watch), lambda value: "active_run" not in value)
            assert len(list((root / "out").rglob("*.items.jsonl.gz"))) == 1
            request(sock, f"{watch}/actions", {"action": "pause", "idempotency_key": "pause"}, 202)

            assert "records" in request(sock, "capabilities")["seeds"]
            config = request(sock, "configurations", {
                "id": "calendar", "mode": "standing", "recipe": "calendar",
            }, 201)
            cal = request(sock, "collections", {
                "configuration_id": "calendar", "revision": config["revision"],
                "idempotency_key": "calendar-start", "run_now": True,
            }, 202)
            cal_url = f"collections/{cal['id']}"
            wait_until(lambda: request(sock, cal_url), lambda value: "active_run" not in value)
            batches = list((root / "out").glob("**/calendar/**/*.items.jsonl.gz"))
            assert len(batches) == 1, batches
            with gzip.open(batches[0], "rt", encoding="utf-8") as stream:
                event = json.loads(stream.readline())
            assert event["schema"] == "ghimera.external-item/2", event
            assert event["event"]["start"] == "2027-01-05T00:00:00+00:00", event
            assert event["url"] == "https://example.test/agenda#17", event

            assert "index" in request(sock, "capabilities")["seeds"]
            config = request(sock, "configurations", {
                "id": "archive", "mode": "standing", "recipe": "archive",
            }, 201)
            valid_zip = archive.read_bytes()
            archive.write_bytes(b"PK\x03\x04broken")
            indexed = request(sock, "collections", {
                "configuration_id": "archive", "revision": config["revision"],
                "idempotency_key": "archive-start", "run_now": True,
            }, 202)
            archive_url = f"collections/{indexed['id']}"
            wait_until(lambda: request(sock, archive_url), lambda value: "active_run" not in value)
            run = request(sock, f"{archive_url}/runs")["items"][0]
            receipt = request(sock, f"{archive_url}/runs/{run['id']}")["receipt"]
            assert receipt["feed"]["written"] == 0, receipt
            assert any(fault["reason"] == "index_unreadable" for fault in receipt["refusals"]), receipt

        archive.write_bytes(valid_zip)

        with service(command, sock):
            assert request(sock, revalidation_route, capture_round["leads"][0]) == {"revalidated": True}
            recovered_after_restart = request(sock, f"{conditional_url}/rounds",
                                              {**recoverable, "round_id": "after-daemon-restart"}, 202)
            assert recovered_after_restart["id"] == again["id"]
            assert len(request(sock, f"{conditional_url}/runs")["items"]) == 3
            assert request(sock, deferred_url)["deadline"] == deferred["deadline"]
            assert request(sock, f"{deferred_url}/runs")["items"] == []
            lead = {**round_request, "round_id": "first-leads"}
            first = request(sock, f"{deferred_url}/rounds", lead, 202)
            wait_until(lambda: request(sock, deferred_url), lambda value: value["state"] == "awaiting_round")
            assert request(sock, "collections", deferred_start, 202) == deferred
            assert request(sock, f"{deferred_url}/rounds", lead, 202) == first
            assert len(request(sock, f"{deferred_url}/runs")["items"]) == 1
            reports = request(sock, f"{deferred_url}/runs/{first['id']}")
            assert reports["receipt"]["feed"]["written"] == 1
            assert request(sock, f"{deferred_url}/actions", {
                "action": "complete", "idempotency_key": "deferred-complete",
            }, 202)["state"] == "completed"
            request(sock, f"{archive_url}/actions", {
                "action": "run_now", "idempotency_key": "archive-retry",
            }, 202)
            wait_until(lambda: request(sock, archive_url), lambda value: "active_run" not in value)
            batches = list((root / "out").glob("**/outlet_fetch/**/*.items.jsonl.gz"))
            assert len(batches) == 1, batches
            with gzip.open(batches[0], "rt", encoding="utf-8") as stream:
                rows = [json.loads(line) for line in stream]
            assert [row["url"] for row in rows] == [
                "https://example.test/archive/1", "https://example.test/archive/2",
            ], rows
            for row in rows:
                evidence = row["provider_record"]["index_discovery"]
                assert evidence["file_url"] == "https://example.test/latest.zip", evidence
                assert evidence["file_sha256"] == hashlib.sha256(archive.read_bytes()).hexdigest(), evidence
            assert request(sock, f"collections/{mission_id}")["state"] == "completed"
            assert request(sock, watch)["state"] == "paused"
            assert request(sock, f"{watch}/actions", {"action": "resume", "idempotency_key": "resume"}, 202)["state"] == "active"
            assert request(sock, f"{watch}/actions", {"action": "stop", "idempotency_key": "stop"}, 202)["state"] == "stopped"

        # Reopen a pre-index database with a missed schedule, a queued mission and an expired planner.
        queued_id, expired_id = "legacy-queued", "legacy-expired"
        queued_url, expired_url = f"collections/{queued_id}", f"collections/{expired_id}"
        due_at = int(time.time()) - 10
        run_id = "0000000000000001"
        with contextlib.closing(sqlite3.connect(root / "state" / "watch-state.sqlite3")) as db, db:
            db.execute("DROP INDEX IF EXISTS native_control_pending")
            db.execute("DROP INDEX IF EXISTS native_control_timed")
            db.execute("DROP INDEX IF EXISTS native_control_revalidated")
            db.execute("UPDATE native_control SET value=json_set(value,'$.next_run_at',?) WHERE kind='collections' AND id=?",
                       (due_at, cal["id"]))
            db.executemany("INSERT INTO native_control(kind,id,value) VALUES ('collections',?,?)", (
                (f"historical-{i:04d}", json.dumps({"id": f"historical-{i:04d}", "mode": "mission", "state": "completed"}))
                for i in range(250)
            ))
            db.executemany("INSERT INTO native_control(kind,id,value) VALUES (?,?,?)", (
                ("collections", queued_id, json.dumps({**collected, "id": queued_id, "deadline": time.time() + 60})),
                ("collections", expired_id, json.dumps({**deferred, "id": expired_id, "deadline": due_at})),
                (f"runs:{queued_id}", run_id, json.dumps({"id": run_id, "state": "queued", "queued_at": due_at})),
            ))

        with service(command, sock):
            assert request(sock, revalidation_route, capture_round["leads"][0]) == {"revalidated": True}
            wait_until(lambda: request(sock, queued_url), lambda value: value["state"] == "completed")
            expired = request(sock, expired_url)
            assert expired["state"] == "completed" and expired["completion_reason"] == "deadline", expired
            runs = wait_until(lambda: request(sock, f"{cal_url}/runs")["items"],
                              lambda rows: any(row.get("scheduled_at") == due_at and row["state"] == "completed" for row in rows))
            scheduled = next(row for row in runs if row.get("scheduled_at") == due_at)
            queued = request(sock, f"{queued_url}/runs/{run_id}")
            assert due_at < queued["started_at"] <= scheduled["started_at"], (queued, scheduled)
            assert scheduled["scheduled_at"] <= scheduled["queued_at"] <= scheduled["started_at"]
            assert request(sock, "collections/historical-0249")["state"] == "completed"

        # A saved delivery retry cannot satisfy an overdue acquisition after restart.
        with contextlib.closing(sqlite3.connect(root / "state" / "watch-state.sqlite3")) as db, db:
            (count,) = db.execute(
                "SELECT json_extract(value,'$.run_count') FROM native_control WHERE kind='collections' AND id=?",
                (cal["id"],),
            ).fetchone()
            retry_id = f"{count + 1:016d}"
            due = int(time.time()) - 10
            db.execute("INSERT INTO native_control(kind,id,value) VALUES (?,?,?)", (
                f"runs:{cal['id']}", retry_id, json.dumps({
                    "id": retry_id, "state": "queued", "queued_at": due - 1,
                    "revision": cal["revision"], "delivery_only": True,
                }),
            ))
            db.execute("UPDATE native_control SET value=json_set(value,'$.next_run_at',?,"
                       "'$.active_run',?,'$.run_count',?) WHERE kind='collections' AND id=?",
                       (due, retry_id, count + 1, cal["id"]))

        (bodies / "agenda").write_text('{"data":{"events":[{"id":17,"title":"Revised meeting day","day":20270106}]}}')
        with service(command, sock):
            retry = wait_until(lambda: request(sock, f"{cal_url}/runs/{retry_id}"),
                               lambda row: row["state"] == "completed")
            assert retry["delivery_only"] and not retry["receipt"]["hosts"]
            assert "scheduled_at" not in retry
            runs = wait_until(lambda: request(sock, f"{cal_url}/runs?after={retry_id}")["items"],
                              lambda rows: any(row["state"] == "completed" for row in rows), timeout=5)
            acquisition, = runs
            assert acquisition["scheduled_at"] == due
            assert acquisition["started_at"] >= retry["finished_at"]
            receipt = request(sock, f"{cal_url}/runs/{acquisition['id']}")["receipt"]
            assert receipt["feed"]["written"] == 1


def test_search_engines(binary):
    asked = []

    class Engine(BaseHTTPRequestHandler):
        def do_GET(self):
            asked.append((self.path, dict(self.headers)))
            body = json.dumps({"results": [
                {"url": "https://waiting.invalid/report", "title": "Not decided"},
                {"url": "https://waiting.invalid/second", "title": "Not decided"},
            ]}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    server = ThreadingHTTPServer(("127.0.0.1", 0), Engine)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            recipes = root / "recipes"
            recipes.mkdir()
            recipe = recipes / "search.toml"
            recipe.write_text("""schema = "ghimera.watch/2"
watch_id = "search"
title = "Search"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "open"
hosts = ["site.invalid"]
seeds = [{url = "https://site.invalid/", kind = "search", query = "island ferry", open_web = true}]
[sites.references]
discover_cited_by = true
""")
            decisions = root / "decisions.toml"
            decisions.write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "test.site"
sources = ["outlet_fetch"]
hosts = ["site.invalid"]
decision = "collect"
robots = "obey"
""")
            engines = root / "search.toml"
            searxng = f"""[search]
schema = "chimera.searxng/1"
endpoint = "http://127.0.0.1:{server.server_port}/search"
approved_addresses = ["127.0.0.1"]
language = "ja"
[limits]
calls_per_day = 5
"""
            engines.write_text(searxng)
            options = ["--decisions", str(decisions), "--allow-sources", "outlet_fetch"]
            command = [binary, "preflight", *options, "--specs", str(recipes)]

            def preflight(*more):
                done = subprocess.run([*command, *more], capture_output=True, text=True, timeout=30)
                return done.returncode, json.loads(done.stdout)

            code, report = preflight()
            assert code == 1 and report["search"] == "unconfigured"
            assert report["recipes"][0]["standing_refusal"] == "recipe_requires_search_worker", report
            code, report = preflight("--search", str(engines))
            assert code == 0 and report["search"] == "ready", report
            engines.write_text('[search]\nschema = "ghimera.gemini-grounding/1"\nkey_env = ["GHN_TEST_ABSENT"]\n')
            code, report = preflight("--search", str(engines))
            assert code == 1 and report["search"] == "no credential in $GHN_TEST_ABSENT", report
            assert not asked
            engines.write_text(searxng)
            run = [binary, "run", *options, "--state", str(root / "state"), "--out", str(root / "out"),
                   "--egress", "test", "--search", str(engines), str(recipe)]
            done = subprocess.run(run, capture_output=True, text=True, timeout=60)
            receipt = json.loads(done.stdout.splitlines()[-1])
            assert receipt["searches"] == {
                "searxng": {"answers": 2, "calls": 1, "calls_today": 1, "failed": 0},
            }, receipt
            waiting, = receipt["refusals"]
            assert (waiting["host"], waiting["reason"]) == ("waiting.invalid", "terms_undecided"), receipt
            assert receipt["hosts"] == []  # nothing but the engine was contacted
            (path, headers), = asked
            assert path == "/search?q=island+ferry&language=ja&safesearch=0&time_range=&format=json"
            assert not {"Cookie", "Referer", "Authorization"} & set(headers)

            sock = root / "collector.sock"
            api = [binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(root / "state"),
                   "--out", str(root / "out"), *options, "--search", str(engines)]
            with service(api, sock):
                capabilities = request(sock, "capabilities")
                assert capabilities["search_seeds"] and capabilities["grounding"] and capabilities["references"]
                assert request(sock, "configurations", {"id": "s", "mode": "standing", "recipe": "search"}, 201)
    finally:
        server.shutdown()
        server.server_close()


def test_grounding(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "collector.sock"
        recipes = root / "recipes"
        recipes.mkdir()
        (recipes / "grounded.toml").write_text("""schema = "ghimera.watch/1"
watch_id = "grounded"
title = "Public agenda"
record_source = "calendar"
schedule = "0 0 29 2 *"

[[sites]]
site_id = "agenda"
hosts = ["blocked.test"]
seeds = [{url = "https://blocked.test/agenda", kind = "item"}]
[sites.grounding]
query = "Find the public agenda"
max_hosts = 1
max_pages = 2

[[sites]]
site_id = "working"
hosts = ["working.test"]
seeds = [{url = "https://working.test/notice", kind = "item"}]

[[sites]]
site_id = "expired"
hosts = ["working.test"]
seeds = [{url = "https://working.test/expired", kind = "item"}]
[sites.grounding]
query = "Expired page should never trigger search"
""")
        (recipes / "citation.toml").write_text("""schema = "ghimera.watch/2"
watch_id = "citation"
title = "Reviewed citation"
record_source = "calendar"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "citation"
hosts = ["citation.test"]
seeds = [{url = "https://citation.test/statement", kind = "item"}]
""")
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"

[[decision]]
id = "test.primary"
sources = ["calendar"]
hosts = ["blocked.test", "working.test"]
decision = "collect"
robots = "obey"

[[decision]]
id = "test.citations"
sources = ["calendar"]
hosts = ["citation.test", "extra.test"]
decision = "collect"
robots = "obey"
""")
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (bodies / "robots").write_text("User-agent: *\nDisallow: /private\n")
        (bodies / "item").write_text(
            "<article><h1>Agenda</h1><p>Public event details.</p></article>"
        )
        (bodies / "empty").write_text("")
        cite = "https://citation.test/statement"
        entries = [
            ("https://blocked.test/robots.txt", 200, "robots"),
            ("https://blocked.test/agenda", 403, "empty"),
            ("https://working.test/robots.txt", 200, "robots"),
            ("https://working.test/notice", 200, "item"),
            ("https://working.test/expired", 410, "empty"),
            ("https://citation.test/robots.txt", 200, "robots"),
            (cite, 200, "item"),
            ("https://citation.test/private", 200, "item"),
        ]

        def write_replay():
            (replay / "index.jsonl").write_text("".join(
                json.dumps({
                    "url": url, "status": status, "body": body,
                    "headers": {"content-type": "text/plain" if body == "robots" else "text/html",
                                "etag": f'"{body}"'},
                }) + "\n"
                for url, status, body in entries
            ))

        write_replay()
        worker = root / "worker.py"
        worker.write_text("""import json
import sys
import time
from pathlib import Path

root = Path(__file__).parent
for line in sys.stdin:
    request = json.loads(line)
    result = {"schema": request["schema"], "id": request["id"], "ok": True}
    if request["op"] == "hello":
        result["ops"] = ["hello", "ground_search"]
    elif request["op"] == "ground_search":
        assert request["query"] == "Find the public agenda"
        assert 0 < request["timeout_seconds"] <= 300
        if (root / "stall").exists():
            (root / "in-search").touch()
            deadline = time.monotonic() + 30
            while (root / "stall").exists() and time.monotonic() < deadline:
                time.sleep(0.025)
        result["provider"] = "demo/provider-1"
        result["leads"] = [
            {"url": url, "title": "Public source"} for url in (
                "https://blocked.test/agenda",
                "https://user@citation.test/unauthorized",
                "https://unapproved.test/no-decision",
                "https://citation.test/statement#source",
                "https://citation.test/statement",
                "https://extra.test/over-host-limit",
                "https://citation.test/private",
                "https://citation.test/over-page-limit",
            )
        ]
        assert len(result["leads"]) == request["results"]
    print(json.dumps(result), flush=True)
""")
        command = [
            binary, "api", "--socket", str(sock), "--state", str(root / "state"),
            "--out", str(root / "out"), "--decisions", str(decisions),
            "--allow-sources", "calendar", "--specs", str(recipes), "--replay", str(replay),
        ]
        definition = {"id": "grounded-watch", "mode": "standing", "recipe": "grounded"}

        def receipt(collection):
            wait_until(lambda: request(sock, collection), lambda value: "active_run" not in value)
            runs = request(sock, f"{collection}/runs")["items"]
            run = max(runs, key=lambda item: item["queued_at"])
            return request(sock, f"{collection}/runs/{run['id']}")["receipt"]

        with service(command, sock):
            assert request(sock, "capabilities")["grounding"] is False
            assert "recipe_requires_grounding_worker" in str(
                request(sock, "configurations", definition, 409)
            )

        command.extend(["--worker", f"{sys.executable} {worker}"])
        with service(command, sock):
            assert request(sock, "capabilities")["grounding"] is True
            standing = request(sock, "configurations", definition, 201)
            collection = request(sock, "collections", {
                "configuration_id": standing["id"], "revision": standing["revision"],
                "idempotency_key": "grounding-standing", "run_now": True,
            }, 202)
            standing_url = f"collections/{collection['id']}"
            report = receipt(standing_url)
            assert report["feed"]["written"] == 2, report
            ground, = report["grounded"]
            assert ground["site_id"] == "agenda" and ground["trigger"].startswith("blocked:")
            assert (ground["leads"], ground["hosts"], ground["pages"]) == (8, ["citation.test"], 1)
            assert {row["reason"] for row in report["refusals"]} >= {
                "blocked", "item_unavailable", "terms_undecided", "robots_disallowed",
            }, report
            assert {row["host"] for row in report["hosts"]} == {
                "blocked.test", "working.test", "citation.test",
            }, report
            rows = []
            for batch in (root / "out").rglob("*.items.jsonl.gz"):
                with gzip.open(batch, "rt", encoding="utf-8") as stream:
                    rows.extend(json.loads(line) for line in stream)
            assert {row["url"] for row in rows} == {cite, "https://working.test/notice"}
            item = next(row for row in rows if row["url"] == cite)
            digest = hashlib.sha256(f"grounded\nagenda:grounded:{cite}".encode()).hexdigest()
            assert item["item_id"] == f"calendar.grounded.{digest[:32]}"
            assert item["provenance"]["terms_decision_id"] == "test.citations"
            assert item["grounding"] == {
                "from_site": "agenda", "query": "Find the public agenda",
                "citation_url": cite, "provider": "demo/provider-1",
            }

            mission = request(sock, "configurations", {
                **definition, "id": "grounded-mission", "mode": "mission",
                "max_requests": 12, "max_seconds": 30,
            }, 201)
            start = {"configuration_id": mission["id"], "revision": mission["revision"]}
            collection = request(sock, "collections", {
                **start, "idempotency_key": "grounding-mission",
            }, 202)
            mission_url = f"collections/{collection['id']}"
            report = receipt(mission_url)
            assert report["feed"]["written"] == 2 and report["grounded"][0]["pages"] == 1
            assert list((root / "state" / "missions" / collection["id"]).rglob("*.items.jsonl.gz"))
            assert {origin for batch in report["feed"]["batches"] for origin in batch["evidence_origins"]} == {
                "https://working.test", "https://citation.test",
            }
            target = request(sock, "configurations", {"id": "citation", "mode": "standing", "recipe": "citation"}, 201)
            promotion = {"configuration_id": "citation", "revision": target["revision"], "url": cite,
                         "run_id": collection["active_run"], "idempotency_key": "adopt-citation"}
            promoted = request(sock, f"{mission_url}/promotions", promotion, 202)
            assert promoted["promoted_from"]["origin"] == "https://citation.test" and "active_run" not in promoted

            # Single-hop research captures remain scoped to the exact admitted URL.
            collection = request(sock, "collections", {
                **start, "idempotency_key": "grounding-capture",
                "await_rounds": True, "defer_initial_run": True,
            }, 202)
            capture_url = f"collections/{collection['id']}"
            request(sock, f"{capture_url}/rounds", {
                "round_id": "capture", "capture": {"max_bytes": 4096, "max_seconds": 5},
                "leads": [{"site_id": "agenda", "url": "https://blocked.test/agenda"}],
            }, 202)
            report = receipt(capture_url)
            assert "grounded" not in report and report["feed"]["written"] == 0

            (root / "stall").touch()
            collection = request(sock, "collections", {
                **start, "idempotency_key": "grounding-cancel",
            }, 202)
            cancel_url = f"collections/{collection['id']}"
            wait_until(lambda: (root / "in-search").exists(), bool)
            queued = request(sock, "collections", {**start, "idempotency_key": "queued-under-grounding"}, 202)
            metrics = request(sock, "metrics")
            assert metrics["schema"] == "ghimera.collection-metrics/1"
            assert metrics["runs"] == {"queued": 1, "running": 1}, metrics
            assert metrics["outbox"] == {"entries": 1, "items": 1, "reservations": 0}, metrics
            request(sock, f"collections/{queued['id']}/actions", {"action": "cancel", "idempotency_key": "cancel-queued"}, 202)
            request(sock, f"{cancel_url}/actions", {
                "action": "cancel", "idempotency_key": "cancel",
            }, 202)
            assert receipt(cancel_url)["grounded"][0]["refused"] == "grounding_deferred"
            assert request(sock, cancel_url)["state"] == "cancelled"

        (root / "stall").unlink()
        entries[-2] = (cite, 304, "empty")
        write_replay()
        with service(command, sock):
            assert request(sock, f"{mission_url}/promotions", promotion, 202) == promoted
            assert request(sock, f"collections/{promoted['id']}/runs")["items"] == []
            request(sock, f"{standing_url}/actions", {
                "action": "run_now", "idempotency_key": "search-again",
            }, 202)
            report = receipt(standing_url)
            assert report["feed"]["written"] == 0 and report["items_unchanged"] == 2, report
            assert report["grounded"][0]["pages"] == 1
            citation = next(row for row in report["hosts"] if row["host"] == "citation.test")
            assert citation["not_modified"] == 1

            expiring = request(sock, "collections", {**start, "idempotency_key": "expires-while-busy",
                                                      "await_rounds": True, "defer_initial_run": True}, 202)

        # Install deterministic due times with the fixture daemon stopped.
        with contextlib.closing(sqlite3.connect(root / "state" / "watch-state.sqlite3")) as db, db:
            due = round(time.time() + 4, 3)
            db.executemany("UPDATE native_control SET value=json_set(value,?,?) WHERE kind='collections' AND id=?", (
                ("$.next_run_at", due, standing_url.split("/")[-1]),
                ("$.next_run_at", due, promoted["id"]),
                ("$.deadline", due, expiring["id"]),
            ))

        (root / "in-search").unlink()
        (root / "stall").touch()
        with service(command, sock), contextlib.ExitStack() as cleanup:
            cleanup.callback((root / "stall").unlink, missing_ok=True)
            slow = request(sock, f"{standing_url}/actions", {"action": "run_now", "idempotency_key": "hold-timer"}, 202)
            wait_until((root / "in-search").exists, bool)
            promoted_url = f"collections/{promoted['id']}"
            queued = wait_until(lambda: request(sock, f"{promoted_url}/runs")["items"], bool)[0]
            assert queued["state"] == "queued" and queued["scheduled_at"] == due, queued
            assert request(sock, "metrics")["runs"] == {"queued": 1, "running": 1}
            current = request(sock, standing_url)
            assert current["active_run"] == slow["id"] and current["next_run_at"] == due, current
            expiry = wait_until(lambda: request(sock, f"collections/{expiring['id']}"),
                                lambda value: value["state"] == "completed")
            assert expiry["completion_reason"] == "deadline"

            later = request(sock, "collections", {**start, "idempotency_key": "after-timer"}, 202)
            (root / "stall").unlink()
            later_url = f"collections/{later['id']}/runs/{later['active_run']}"
            later_run = wait_until(lambda: request(sock, later_url), lambda value: value["state"] == "completed")
            scheduled = request(sock, f"{promoted_url}/runs/{queued['id']}")
            assert scheduled["state"] == "completed" and scheduled["started_at"] <= later_run["started_at"]
            watch_runs = wait_until(lambda: request(sock, f"{standing_url}/runs")["items"],
                                    lambda runs: any(row.get("scheduled_at") == due and row["state"] == "completed"
                                                     for row in runs))
            assert sum(row.get("scheduled_at") == due for row in watch_runs) == 1


def test_watch_request(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "collector.sock"
        recipes = root / "recipes"
        recipes.mkdir()
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"

[[decision]]
id = "test.outlet"
sources = ["outlet_fetch"]
hosts = ["example.test", "other.test"]
decision = "collect"
robots = "owner_override"
robots_override_decision = "test-owner"
""")
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (bodies / "robots").write_text("User-agent: *\nDisallow: /guarded\n")
        (bodies / "index").write_text(
            '<a href="/article">Relevant notice</a><a href="/ignore">Another item</a>'
        )
        (bodies / "item").write_text("<article><h1>Notice</h1><p>Original article.</p></article>")
        paths = [
            ("example.test/robots.txt", "robots", "text/plain"),
            ("example.test/index", "index", "text/html"),
            ("example.test/article", "item", "text/html"),
            ("example.test/ignore", "item", "text/html"),
            ("example.test/seed", "item", "text/html"),
            ("example.test/guarded", "item", "text/html"),
            ("other.test/robots.txt", "robots", "text/plain"),
            ("other.test/seed", "item", "text/html"),
            ("example.test/redirect", "item", "text/html"),
            ("example.test/redirect-guarded", "item", "text/html"),
        ]
        redirects = {
            "example.test/redirect": "https://other.test/seed",
            "example.test/redirect-guarded": "https://other.test/guarded",
        }
        (replay / "index.jsonl").write_text("".join(
            json.dumps({
                "url": "https://" + path, "status": 302 if path in redirects else 200, "body": body,
                "headers": {"content-type": mime, "location": redirects.get(path, "")},
            }) + "\n"
            for path, body, mime in paths
        ))
        command = [
            binary, "api", "--socket", str(sock), "--state", str(root / "state"),
            "--out", str(root / "out"), "--decisions", str(decisions),
            "--allow-sources", "outlet_fetch,calendar", "--specs", str(recipes),
            "--replay", str(replay),
        ]
        watch = {
            "schema": "ghimera.watch-request/1",
            "request_id": "agenda-demo",
            "record_source": "outlet_fetch",
            "requested_by": "fixture",
            "reason": "Fill a missing source",
            "urls": [
                "https://example.test/seed", "https://example.test/guarded",
                "https://unapproved.test/notice",
            ],
            "lists": [{"url": "https://example.test/index"}],
            "terms": ["relevant"],
            "language": "en",
            "max_items": 12,
        }

        def finished(accepted):
            target = f"collections/{accepted['id']}"
            state = wait_until(lambda: request(sock, target),
                               lambda value: "active_run" not in value)
            assert state["state"] == "completed", state
            assert state["deadline"] == state["deadline_seconds"] + request(
                sock, f"{target}/runs/0000000000000001"
            )["started_at"]
            return request(sock, f"{target}/runs/0000000000000001")["receipt"]

        with service(command, sock):
            assert not request(sock, "capabilities")["watch_requests"]
            request(sock, "watch-requests", watch, 409)
        with service([*command, "--watch-request-sources", ""], sock):
            assert not request(sock, "capabilities")["watch_requests"]
            request(sock, "watch-requests", watch, 409)
        command.extend(["--watch-request-sources", "outlet_fetch"])
        with service(command, sock):
            assert request(sock, "capabilities")["watch_requests"]
            request(sock, "watch-requests", {**watch, "record_source": "calendar"}, 403)
            request(sock, "watch-requests", {
                **watch, "urls": ["https://name@example.test/seed"],
            }, 400)
            request(sock, "watch-requests", {**watch, "cookies": {"session": "fixture"}}, 400)
            accepted = request(sock, "watch-requests", watch, 202)
            assert accepted["watch_id"] == "req-agenda-demo"
            assert accepted["requested_by"] == watch["requested_by"]
            # Digest from the incumbent Python WatchRequest.to_spec() for this request.
            assert accepted["spec_sha256"] == (
                "7ec623ca41039161b805270a730f14192296cf322ca36f69a771899e5cf4f23a"
            )
            assert request(sock, "watch-requests", watch, 202) == accepted
            request(sock, "watch-requests", {**watch, "reason": "Changed request"}, 409)
            report = finished(accepted)
            assert report["feed"]["written"] == 2, report
            assert {entry["reason"] for entry in report["refusals"]} == {
                "terms_undecided", "robots_disallowed",
            }, report
            rows = []
            for batch in (root / "out").rglob("*.items.jsonl.gz"):
                with gzip.open(batch, "rt", encoding="utf-8") as stream:
                    rows.extend(json.loads(line) for line in stream)
            assert {row["url"] for row in rows} == {
                "https://example.test/seed", "https://example.test/article",
            }, rows
            for row in rows:
                watch_id = "req-agenda-demo"
                digest = hashlib.sha256(f"{watch_id}\nreq.example.test:{row['url']}".encode())
                assert row["item_id"] == f"outlet_fetch.{watch_id}.{digest.hexdigest()[:32]}"
                assert row["watch"]["spec_sha256"] == accepted["spec_sha256"]
            assert not (root / "state" / "missions").exists()
            redirected = request(sock, "watch-requests", {
                **watch, "request_id": "agenda-redirect",
                "urls": ["https://example.test/redirect", "https://example.test/redirect-guarded"],
                "lists": [], "hosts": ["other.test"],
            }, 202)
            report = finished(redirected)
            assert report["feed"]["written"] == 1, report
            denied, = report["refusals"]
            assert denied["reason"] == "robots_disallowed"
            assert denied["url"] == "https://other.test/guarded"
            batch, = report["feed"]["batches"]
            item_file, = batch["keys"]
            with gzip.open(root / "out" / item_file["key"], "rt", encoding="utf-8") as stream:
                followed = json.loads(stream.readline())["provider_record"]["http"]
            assert followed["request_url"] == "https://example.test/redirect"
            assert followed["final_url"] == "https://other.test/seed"
            assert followed["hops"] == ["https://example.test/redirect"]

        with service(command + ["--requests-under-decision"], sock):
            assert request(sock, "watch-requests", watch, 202) == accepted
            previous = request(sock, "watch-requests/agenda-demo")
            assert previous["state"] == "completed" and previous["run_count"] == 1
            authorized = request(sock, "watch-requests", {
                **watch, "request_id": "agenda-authorized",
                "urls": ["https://example.test/guarded"], "lists": [],
            }, 202)
            report = finished(authorized)
            assert report["feed"]["written"] == 1 and not report["refusals"], report
            constrained = request(sock, "watch-requests", {
                **watch, "request_id": "agenda-budget", "max_items": 1,
                "urls": ["https://example.test/seed", "https://other.test/seed"], "lists": [],
            }, 202)
            assert finished(constrained)["feed"]["written"] == 1

        # Inspect a queued copy of the redirect request without scheduling it again.
        snapshot = root / "inspect-requests"
        snapshot.mkdir(mode=0o700)
        with sqlite3.connect(root / "state" / "watch-state.sqlite3") as original:
            with sqlite3.connect(snapshot / "watch-state.sqlite3") as copied:
                original.backup(copied)
                copied.execute("""UPDATE native_control
                    SET value=json_set(json_remove(value,'$.deadline'),'$.state','queued',
                                       '$.active_run','0000000000000001')
                    WHERE kind='collections' AND id=?""", (redirected["id"],))
        check = [binary, "preflight", "--inspect-state", str(snapshot), "--decisions", str(decisions),
                 "--allow-sources", "outlet_fetch"]
        allowed = subprocess.run([*check, "--watch-request-sources", "outlet_fetch"], capture_output=True,
                                 text=True, check=True, timeout=15)
        saved, = json.loads(allowed.stdout)["saved_collections"]
        assert saved["collection_id"] == redirected["id"] and saved["spec_sha256"] == redirected["spec_sha256"]
        assert saved["ok"] and not saved["seed_refusals"]
        denied = subprocess.run(check, capture_output=True, text=True, timeout=15)
        assert denied.returncode == 1, denied
        saved, = json.loads(denied.stdout)["saved_collections"]
        assert saved["reason"] == "watch_request_source_not_allowed"


def test_watch_media(binary, *, scoped=False):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "api.sock"
        recipes = root / "recipes"
        recipes.mkdir()
        thread = "/test/read.cgi/demo/1700000001/"
        (recipes / "media.toml").write_text(f"""schema = "ghimera.watch/2"
watch_id = "attachments"
record_source = "forum_web"
title = "Attachment fixture"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "article"
hosts = ["publisher.test"]
seeds = [{{url = "https://publisher.test/article", kind = "item"}}]
[sites.media]
capture = true
hosts = ["alias.test", "assets.test", "unapproved.test"]
[[sites]]
site_id = "thread"
hosts = ["publisher.test"]
seeds = [{{url = "https://publisher.test{thread}", kind = "item"}}]
item_kind = "forum_thread"
[sites.conversation]
dialect = "5ch"
[sites.media]
capture = true
hosts = ["assets.test", "held.test"]
""")
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "test.media"
sources = ["forum_web"]
hosts = ["publisher.test", "alias.test", "assets.test", "held.test"]
decision = "collect"
robots = "obey"
""")
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (bodies / "article").write_text("""
<main><h1>Asset test</h1>
<img data-src="https://alias.test/start.png">
<a href="https://unapproved.test/rejected.png">Unapproved</a></main>
""")
        (bodies / "thread").write_text("""
<h1 id="threadtitle">Thread</h1>
<div class="post" data-id="1"><span class="postusername">Writer</span>
  <div class="post-content"><img src="https://assets.test/ok.png">First</div></div>
<div class="post" data-id="2"><span class="postusername">Reply</span>
  <div class="post-content"><a href="https://held.test/secret.png">Image</a> &gt;&gt;1</div>
</div>
""")
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        png = b"\x89PNG\r\n\x1a\n" + b"x" * 131072
        (bodies / "image").write_bytes(png)
        (bodies / "redirect").write_text("")
        rows = [
            ("publisher.test/article", "article", 200, ""),
            ("publisher.test" + thread, "thread", 200, ""),
            ("alias.test/start.png", "redirect", 302, "https://assets.test/ok.png"),
            ("assets.test/ok.png", "image", 200, ""),
        ]
        for host in ("publisher.test", "alias.test", "assets.test", "held.test"):
            rows.append((host + "/robots.txt", "robots", 200, ""))
        (replay / "index.jsonl").write_text("".join(
            json.dumps({
                "url": "https://" + url, "status": status, "body": body,
                "headers": {"content-type": "text/plain" if body == "robots" else "text/html",
                            "location": location},
            }) + "\n"
            for url, body, status, location in rows
        ))
        approvals = root / "admissions.json"
        entries = []

        def publish_admission(minutes=10, destination=approvals, collection_id=None, decisions=None):
            partial = root / "new-admissions.json"
            snapshot = {
                "schema": "ghimera.media-admissions/1", "entries": entries if decisions is None else decisions,
                "expires_at": (datetime.now(timezone.utc) + timedelta(minutes=minutes)).isoformat(),
            }
            if collection_id:
                snapshot["collection_id"] = collection_id
            partial.write_text(json.dumps(snapshot))
            partial.chmod(0o600)
            partial.replace(destination)

        def observed(directory):
            items = {}
            for path in directory.rglob("*.items.jsonl.gz"):
                with gzip.open(path, "rt", encoding="utf-8") as body:
                    for line in body:
                        item = json.loads(line)
                        previous = items.get(item["item_id"])
                        if not previous or previous["version"] < item["version"]:
                            items[item["item_id"]] = item
            return list(items.values())

        def admit(pending):
            for item in pending:
                entries.append({
                    "source": item["source"], "item_id": item["item_id"],
                    "content_sha256": item["content_sha256"],
                    "decision": "withheld_person" if item["item_id"].endswith(".p2") else "allow",
                })
            publish_admission()

        def latest(target):
            wait_until(lambda: request(sock, target), lambda value: "active_run" not in value)
            run = max(request(sock, target + "/runs")["items"], key=lambda value: value["id"])
            return request(sock, f"{target}/runs/{run['id']}")["receipt"]

        command = [
            binary, "api", "--socket", str(sock), "--specs", str(recipes),
            "--state", str(root / "state"), "--out", str(root / "out"),
            "--allow-sources", "forum_web", "--decisions", str(decisions),
            "--replay", str(replay),
        ]
        if scoped:
            command.append("--mission-media-admissions")
        definition = {"id": "media-watch", "recipe": "media", "mode": "standing"}
        mission_definition = {**definition, "id": "media-mission", "mode": "mission",
                              "max_requests": 20, "max_seconds": 60}
        with service(command, sock):
            capabilities = request(sock, "capabilities")
            assert capabilities["watch_media"] is False
            assert capabilities.get("mission_media_admissions", False) is scoped
            request(sock, "configurations", definition, 409)
            request(sock, "configurations", mission_definition, 201 if scoped else 409)

        publish_admission()
        with service(command + ["--media-admissions", str(approvals)], sock):
            assert request(sock, "capabilities")["watch_media"] is True
            standing = request(sock, "configurations", definition, 201)
            col = request(sock, "collections", {
                "configuration_id": standing["id"], "revision": standing["revision"],
                "idempotency_key": "watch-media", "run_now": True,
            }, 202)
            target = f"collections/{col['id']}"
            first = latest(target)
            assert first["feed"]["written"] == 4, first
            assert {row["host"] for row in first["hosts"]} == {"publisher.test"}
            assert len(first["media_pending"]) == 3
            assert all(set(row) == {"source", "item_id", "content_sha256", "filed_month"}
                       for row in first["media_pending"])
            admit(first["media_pending"])
            request(sock, target + "/actions", {"action": "run_now", "idempotency_key": "admitted"}, 202)
            second = latest(target)
            assert {row["host"] for row in second["hosts"]} == {
                "publisher.test", "assets.test", "alias.test",
            }, second
            found = {row["watch"]["item_kind"]: row for row in observed(root / "out")
                     if row["watch"]["item_kind"] != "forum_post"}
            posts = {row["thread"]["post_id"].split("#")[-1]: row for row in observed(root / "out")
                     if row["watch"]["item_kind"] == "forum_post"}
            assert "media_refs" not in found["forum_thread"]
            assert posts["2"]["media_refs"] == [
                {"ordinal": 0, "kind_index": 0, "kind": "image", "outcome": "withheld_person"},
            ]
            refs = found["article"]["media_refs"]
            assert [ref["outcome"] for ref in refs] in (
                ["stored", "url_refused"], ["stored_dedup", "url_refused"],
            )
            assert refs[0]["bytes"] == len(png) and refs[0]["content_type"] == "image/png"
            assert refs[0]["sha256"] == hashlib.sha256(png).hexdigest()
            assert posts["1"]["media_refs"][0]["key"] == refs[0]["key"]
            assert (root / "out" / refs[0]["key"]).read_bytes() == png
            assert sum(len(entry.get("media_manifests", []))
                       for batch in second["feed"]["batches"] for entry in batch["keys"]) > 0
            request(sock, target + "/actions", {"action": "run_now", "idempotency_key": "same-media"}, 202)
            repeat = latest(target)
            assert repeat["feed"]["written"] == 0
            assert {row["host"] for row in repeat["hosts"]} == {"publisher.test"}
            publish_admission(minutes=-1)
            request(sock, target + "/actions", {"action": "run_now", "idempotency_key": "stale-media"}, 202)
            expired = latest(target)
            assert expired["media_admissions_unavailable"] and expired["media_pending"]
            assert expired["feed"]["written"] == 0
            assert {row["host"] for row in expired["hosts"]} == {"publisher.test"}
            publish_admission()

            config = request(sock, "configurations", mission_definition, 201)

            def create_mission(key):
                return request(sock, "collections", {
                    "configuration_id": config["id"], "revision": config["revision"],
                    "idempotency_key": key, "await_rounds": True, "defer_initial_run": True,
                }, 202)

            mission = create_mission("media-mission")
            path = f"collections/{mission['id']}"
            leads = [{"site_id": "article", "url": "https://publisher.test/article"}]
            request(sock, path + "/rounds", {"round_id": "page", "leads": leads}, 202)
            initial = latest(path)
            assert initial["feed"]["written"] == 1
            private = root / "state" / "missions" / mission["id"]
            assert not (private / refs[0]["key"]).exists()
            admit(initial["media_pending"])
            if scoped:
                # The same approval in the standing file cannot authorize a private fetch.
                request(sock, path + "/rounds", {"round_id": "standing-only", "leads": leads}, 202)
                pending = latest(path)
                assert pending["media_admissions_unavailable"] and pending["media_pending"] == initial["media_pending"]
                assert not (private / refs[0]["key"]).exists()

                other = create_mission("other-media-mission")
                other_path = f"collections/{other['id']}"
                other_store = root / "state" / "missions" / other["id"]
                request(sock, other_path + "/rounds", {"round_id": "discover", "leads": leads}, 202)
                (other_pending,) = latest(other_path)["media_pending"]
                assert other_pending["item_id"] != initial["media_pending"][0]["item_id"]
                misplaced = [{key: other_pending[key] for key in ("source", "item_id", "content_sha256")}]
                misplaced[0]["decision"] = "allow"
                publish_admission(destination=other_store / "media-admissions.json", collection_id=mission["id"],
                                  decisions=misplaced)
                request(sock, other_path + "/rounds", {"round_id": "foreign-snapshot", "leads": leads}, 202)
                assert latest(other_path)["media_admissions_unavailable"]
                assert not (other_store / refs[0]["key"]).exists()
                publish_admission(destination=private / "media-admissions.json", collection_id=mission["id"])
            request(sock, path + "/rounds", {"round_id": "authorized", "leads": leads}, 202)
            assert latest(path)["feed"]["written"] == 1
            assert (private / refs[0]["key"]).read_bytes() == png
            assert observed(private)[0]["media_refs"][0]["key"] == refs[0]["key"]
            if scoped:
                publish_admission(collection_id=mission["id"])
                request(sock, target + "/actions", {"action": "run_now", "idempotency_key": "private-snapshot"}, 202)
                refused = latest(target)
                assert refused["media_admissions_unavailable"]
                assert {row["host"] for row in refused["hosts"]} == {"publisher.test"}
            recipe = recipes / "media.toml"
            recipe.write_text(recipe.read_text().replace("capture = true", "capture = true\nmax_positions = 3"))
            revised = request(sock, "configurations", definition, 201)
            assert revised["revision"] != standing["revision"]
            assert request(sock, target)["revision"] == standing["revision"]


def test_api_seed(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock = root / "api.sock"
        recipes = root / "recipes"
        recipes.mkdir()

        def api_seed(path, scope):
            return f"""
[[sites.seeds]]
url = "https://records.example.test/{path}?order=recent"
kind = "api"
[sites.seeds.api]
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
cursor_error_path = "error.errors[].reason"
cursor_errors = ["invalidPageToken"]
quota_scope = "{scope}"
daily_units = 4
reserve_units = 1
quota_timezone = "America/Los_Angeles"
quota_error_path = "error.errors[].reason"
quota_errors = ["quotaExceeded"]
[sites.seeds.records]
path = "data.items"
id = "{{id}}"
title = "{{snippet.title}}"
body = "{{snippet.description}}"
published = "snippet.published"
url = "https://publisher.example.test/item/{{snippet.permalink}}"
author_id = "{{snippet.author}}"
author_scope = "example.test"
post_id = "{{id}}"
parent_id = "{{snippet.parent}}"
root_id = "{{snippet.root}}"
post_kind = "comment"
links_path = "snippet.references"
"""

        def recipe(name, site):
            return f"""schema = "ghimera.watch/2"
watch_id = "{name}"
title = "API fixture"
record_source = "forum_web"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "{site}"
hosts = ["records.example.test"]
"""

        (recipes / "documents.toml").write_text(
            recipe("documents", "documents") + "max_items_per_run = 1\n" +
            api_seed("pages", "daily")
        )
        (recipes / "routes.toml").write_text(
            recipe("routes", "api") + api_seed("exhausted", "shared") +
            api_seed("sibling", "shared") + api_seed("other", "independent") + """
[[sites]]
site_id = "normal"
hosts = ["records.example.test"]
seeds = [{url = "https://records.example.test/article", kind = "item"}]
"""
        )
        (recipes / "expiry.toml").write_text(recipe("expiry", "expiry") + api_seed("expiry", "expiry"))
        mapped_seed = (api_seed("edits", "edits").replace("daily_units = 4", "daily_units = 6")
                       .replace('\nid = "{id}"\n', '\nid = "row-{id}"\n')
                       .replace('\nroot_id = ', '\nparent_record_key = "row-{snippet.parent_row_id}"\nroot_id = '))
        (recipes / "edits.toml").write_text(recipe("edits", "edits") + mapped_seed)
        (recipes / "mission-edits.toml").write_text(recipe("mission-edits", "edits") + api_seed("mission-edits", "mission-edits"))
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.api"
sources = ["forum_web"]
hosts = ["records.example.test"]
decision = "collect"
robots = "api_terms"
""")
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)

        def rows(*items, cursor=None, edits=None):
            value = {"data": {"items": [
                {"id": code, "snippet": {
                    "title": f"Title {code}", "description": f"Body {code}",
                    "permalink": code,
                    "published": "2026-12-02T10:15:00Z", "author": "publisher-1",
                    "parent": "one" if code != "one" else "", "root": "one",
                    "references": ["https://publisher.example.test/reference"],
                    **(edits or {}),
                }}
                for code in items
            ]}}
            if cursor:
                value["nextPageToken"] = cursor
            return json.dumps(value)

        first_page = rows("one", "two", cursor="second/+&")
        (bodies / "first").write_text(first_page)
        (bodies / "second").write_text(rows("three"))
        (bodies / "other").write_text(rows("four"))
        (bodies / "limited").write_text('{"error":{"errors":[{"reason":"quotaExceeded"}]}}')
        (bodies / "cursor-first").write_text(rows("after-expiry", cursor="gone"))
        (bodies / "cursor-expired").write_text('{"error":{"errors":[{"reason":"invalidPageToken"}]}}')
        (bodies / "article").write_text("<article><h1>Independent page</h1><p>Body</p></article>")
        (bodies / "edits").write_text(rows("notice", edits={"parent_row_id": "one"}))
        (bodies / "mission-first").write_text(rows("notice", cursor="edited"))
        (bodies / "mission-edited").write_text(rows("notice", edits={"permalink": "corrected"}))
        routes = [
            ("pages?order=recent", "first", 200),
            ("pages?order=recent&pageToken=second%2F%2B%26", "second", 200),
            ("exhausted?order=recent", "limited", 403),
            ("sibling?order=recent", "other", 200),
            ("other?order=recent", "other", 200),
            ("expiry?order=recent", "cursor-first", 200),
            ("expiry?order=recent&pageToken=gone", "cursor-expired", 400),
            ("article", "article", 200),
            ("edits?order=recent", "edits", 200),
            ("mission-edits?order=recent", "mission-first", 200),
            ("mission-edits?order=recent&pageToken=edited", "mission-edited", 200),
        ]
        (replay / "index.jsonl").write_text("".join(
            json.dumps({
                "url": "https://records.example.test/" + url, "status": status, "body": body,
                "headers": {"content-type": "text/html" if body == "article" else "application/json"},
            }) + "\n"
            for url, body, status in routes
        ))
        command = [
            binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(root / "state"),
            "--out", str(root / "out"), "--replay", str(replay), "--allow-sources", "forum_web",
            "--decisions", str(decisions), "--workers", "1",
        ]

        def start(name, mode="standing"):
            spec = {"id": name, "recipe": name, "mode": mode}
            args = {"run_now": True} if mode == "standing" else {}
            if mode == "mission":
                spec.update(max_requests=12, max_seconds=60)
            config = request(sock, "configurations", spec, 201)
            started = request(sock, "collections", {
                **args, "configuration_id": name, "revision": config["revision"],
                "idempotency_key": "start-" + name,
            }, 202)
            return "collections/" + started["id"]

        def latest(path):
            wait_until(lambda: request(sock, path), lambda value: "active_run" not in value)
            run = max(request(sock, path + "/runs")["items"], key=lambda row: row["id"])
            return request(sock, f"{path}/runs/{run['id']}")["receipt"]

        def run_again(path, key):
            request(sock, path + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
            return latest(path)

        with service(command, sock):
            assert "api" in request(sock, "capabilities")["seeds"]
            path = start("documents")
            first = latest(path)
            assert first["feed"]["written"] == 1
            assert first["sites"]["documents"]["api_pending_rows"] == 1
        # A restarted run finishes the original admitted page without asking for it again.
        (bodies / "first").write_text("not JSON")
        with service(command, sock):
            resumed = run_again(path, "resume")
            assert resumed["feed"]["written"] == 1 and resumed["hosts"] == [], resumed
            last = run_again(path, "cursor")
            assert last["feed"]["written"] == 1
            assert "second%2F" not in json.dumps(last)
            (bodies / "first").write_text(first_page)
            repeated = run_again(path, "quota")
            assert repeated["feed"]["written"] == 0
            assert any(fault["reason"] == "api_quota_deferred" for fault in repeated["refusals"])
            assert repeated["hosts"][0]["requests"] == 1

            mission = start("routes", "mission")
            report = latest(mission)
            assert report["feed"]["written"] == 2, report
            refusals = [fault for fault in report["refusals"] if fault["reason"] == "api_quota_deferred"]
            assert len(refusals) == 2 and report["hosts"][0]["requests"] == 3, report
            assert request(sock, mission)["state"] == "completed"
            identity = mission.split("/")[-1]
            assert list((root / "state" / "missions" / identity).rglob("*.items.jsonl.gz"))
            public = []
            for batch in (root / "out").rglob("*.items.jsonl.gz"):
                with gzip.open(batch, "rt", encoding="utf-8") as file:
                    public.extend(json.loads(line) for line in file)
            assert {item["text"] for item in public} == {"Body one", "Body two", "Body three"}
            assert all(item["provenance"]["robots"] == "api_terms" for item in public)
            assert all("pageToken" not in json.dumps(item) for item in public)
            reply = next(item for item in public if item["thread"]["post_id"] == "two")
            assert reply["author"] == {"id": "publisher-1", "scope": "example.test"}
            assert reply["thread"]["parent_id"] == reply["thread"]["root_id"] == "one"
            assert reply["watch"]["links"] == ["https://publisher.example.test/reference"]

            expiry = start("expiry")
            refresh = latest(expiry)
            assert refresh["feed"]["written"] == 1
            assert refresh["refusals"][0]["reason"] == "api_cursor_reset"
            assert "pageToken" not in json.dumps(refresh)
            (bodies / "cursor-first").write_text(rows("new-window"))
            recovered = run_again(expiry, "after-expiry")
            assert recovered["feed"]["written"] == 1

            def revisions(directory):
                items = []
                for batch in directory.rglob("*.items.jsonl.gz"):
                    with gzip.open(batch, "rt", encoding="utf-8") as file:
                        items.extend(item for line in file if (item := json.loads(line))["thread"]["post_id"] == "notice")
                return sorted(items, key=lambda item: item["version"])

            path = start("edits")
            assert latest(path)["feed"]["written"] == 1
            (bodies / "edits").write_text(rows("notice", edits={"permalink": "corrected", "parent_row_id": "one"}))
            assert run_again(path, "permalink-only")["feed"]["written"] == 1
            revised_fields = {"permalink": "corrected", "parent": "two", "parent_row_id": "two",
                              "references": ["https://linked.example.test/updated"]}
            (bodies / "edits").write_text(rows("notice", edits=revised_fields))
            assert run_again(path, "reply-and-links")["feed"]["written"] == 1
            (bodies / "edits").write_text(rows("notice", edits={**revised_fields, "parent_row_id": "replacement"}))
            assert run_again(path, "parent-row-key-only")["feed"]["written"] == 1
            assert run_again(path, "unchanged")["feed"]["written"] == 0
            first, corrected, linked, remapped = revisions(root / "out")
            assert first["item_id"] == corrected["item_id"] == linked["item_id"] == remapped["item_id"]
            assert [first["version"], corrected["version"], linked["version"], remapped["version"]] == [1, 2, 3, 4]
            assert first["text"] == corrected["text"] == linked["text"]
            assert corrected["url"] == linked["url"] == "https://publisher.example.test/item/corrected"
            assert linked["thread"]["parent_id"] == "two"
            assert linked["watch"]["links"] == ["https://linked.example.test/updated"]
            assert first["provider_record"]["api_parent_record_key"] == corrected["provider_record"]["api_parent_record_key"] == "row-one"
            assert linked["provider_record"]["api_parent_record_key"] == "row-two"
            assert remapped["provider_record"]["api_parent_record_key"] == "row-replacement"
            assert remapped["thread"] == linked["thread"] and remapped["text"] == linked["text"]

            path = start("mission-edits", "mission")
            assert latest(path)["feed"]["written"] == 2
            mission = root / "state" / "missions" / path.split("/")[-1]
            original, revised = revisions(mission)
            assert original["item_id"] == revised["item_id"] and revised["version"] == 2
            assert revised["url"] == corrected["url"]
            assert revisions(root / "out") == [first, corrected, linked, remapped]


def test_discord_replay(binary):
    """Exercise public page acquisition and offline Discord withdrawal evidence."""
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "api.sock"
        bodies = root / "bodies"
        bodies.mkdir()
        summary = bodies / "summary"
        messages = bodies / "messages"
        summary.write_text(
            '<html><head><meta name="author" content="Fixture author"></head>'
            '<h1>Channel summary</h1><article>Summary of the discussion. '
            '<a href="https://citation.example.test/summary">Reference</a></article></html>'
        )
        link = "https://citation.example.test/first"
        message = {"id": "fixture-message", "text": "A recorded message", "title": "Message",
                   "published": "2026-01-20T12:00:00Z", "links": [link]}
        messages.write_text(json.dumps({"messages": [message]}))
        (bodies / "robots").write_text("User-agent: *\nAllow: /\nDisallow: /public-page/excluded\n")
        index = "".join(json.dumps({
            "url": url, "status": 200,
            "body": body, "headers": {"content-type": mime},
        }) + "\n" for url, body, mime in (
            ("https://pages.example.test/robots.txt", "robots", "text/plain"),
            ("https://pages.example.test/public-page/summary", "summary", "text/html"),
            ("https://pages.example.test/public-page/excluded", "summary", "text/html"),
            ("https://pages.example.test/public-page/wrong-type", "messages", "application/json"),
            ("https://pages.example.test/channels/fixture", "summary", "text/html"),
            ("https://source.example.test/public-fixture/messages", "messages", "application/json"),
        ))
        index += json.dumps({"url": "https://pages.example.test/public-page/redirect", "status": 302, "body": "summary",
                             "headers": {"location": "/channels/fixture"}}) + "\n"
        (root / "index.jsonl").write_text(index)
        (root / "fixture.toml").write_text('''schema = "ghimera.watch/2"
watch_id = "discord-example"
record_source = "discord"
title = "Synthetic Discord input"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1.0
max_delay_seconds = 1.0

[[sites]]
site_id = "channel-summary"
hosts = ["pages.example.test"]
terms_decision = "fixture-summary"
discord_public_paths = ["/public-page"]
max_pages_per_run = 4
seeds = [{url = "https://pages.example.test/public-page/summary", kind = "item"},
         {url = "https://pages.example.test/public-page/excluded", kind = "item"},
         {url = "https://pages.example.test/public-page/redirect", kind = "item"},
         {url = "https://pages.example.test/public-page/wrong-type", kind = "item"}]
item_kind = "channel_summary"
[sites.extraction]
title = ["h1"]
body = ["article"]

[[sites]]
site_id = "channel-messages"
hosts = ["source.example.test"]
terms_decision = "fixture-messages"
discord_public_paths = ["/public-fixture"]
item_kind = "channel_message"
[[sites.seeds]]
kind = "api"
url = "https://source.example.test/public-fixture/messages"
[sites.seeds.api]
[sites.seeds.records]
path = "messages"
id = "{id}"
title = "{title}"
body = "{text}"
url = "https://source.example.test/public-fixture/message/{id}"
published = "published"
links_path = "links"
withdrawal_field = "state.deleted"
require = ["title", "text"]

[[sites]]
site_id = "unapproved-channel"
hosts = ["held.example.test"]
terms_decision = "fixture-held"
discord_public_paths = ["/channel"]
seeds = [{url = "https://held.example.test/channel", kind = "item"}]
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture-summary"
sources = ["discord"]
hosts = ["pages.example.test"]
decision = "collect"
robots = "api_terms"
[[decision]]
id = "fixture-messages"
sources = ["discord"]
hosts = ["source.example.test"]
decision = "collect"
robots = "api_terms"
''')
        state, out = root / "state", root / "out"
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "discord"]

        def current(route, run_id, destination, count):
            run = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"), lambda row: "receipt" in row)
            assert run["state"] == "completed", run
            receipt = run["receipt"]
            assert receipt["feed"]["written"] == count, receipt
            fetched = {host["host"] for host in receipt["hosts"] if host["requests"]}
            assert fetched <= {"pages.example.test", "source.example.test"}
            assert any(row["url"] == "https://held.example.test/channel" for row in receipt["refusals"]), receipt
            assert any(row["url"] == "https://pages.example.test/public-page/excluded"
                       and row["reason"] == "robots_disallowed" for row in receipt["refusals"]), receipt
            assert any(row["reason"] == "discord_public_page_out_of_scope"
                       for row in receipt["refusals"]), receipt
            assert any(row["reason"] == "discord_public_html_required"
                       for row in receipt["refusals"]), receipt
            return [
                json.loads(line)
                for pack in receipt["feed"]["batches"]
                for entry in pack["keys"]
                for line in gzip.decompress((destination / entry["key"]).read_bytes()).splitlines()
            ]

        with service(command, sock):
            capabilities = request(sock, "capabilities")
            assert capabilities["discord_public_pages"] and capabilities["discord_structured_replay"]
            for mode in ("standing", "mission"):
                budgets = {"max_requests": 12, "max_seconds": 30} if mode == "mission" else {}
                cfg = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "fixture", **budgets}, 201)
                start = {"configuration_id": mode, "revision": cfg["revision"], "idempotency_key": mode}
                collection = request(sock, "collections", {**start, **({"run_now": True} if mode == "standing" else {})}, 202)
                route = f"collections/{collection['id']}"
                destination = out if mode == "standing" else state / "missions" / collection["id"]
                records = current(route, collection["active_run"], destination, 2)
                page, = [row for row in records if row["watch"]["item_kind"] == "channel_summary"]
                post, = [row for row in records if row["watch"]["item_kind"] == "channel_message"]
                assert page["text"] == "Summary of the discussion. Reference"
                assert page["watch"]["links"] == ["https://citation.example.test/summary"]
                assert page["watch"]["impersonation"] == "none"
                assert page["provenance"]["robots"] == "allowed" and post["provenance"]["robots"] == "api_terms"
                assert post["url"] == "https://source.example.test/public-fixture/message/fixture-message"
                assert post["text"] == message["text"] and post["watch"]["links"] == [link]
                assert all(row["record_source"] == "discord" and "author" not in row and "thread" not in row
                           for row in records), records
                assert page["item_id"] != post["item_id"]
                if mode == "standing":
                    standing_route, original = route, post

            repeat = request(sock, standing_route + "/actions", {"action": "run_now", "idempotency_key": "repeat"}, 202)
            assert current(standing_route, repeat["id"], out, 0) == []
            message["links"] = ["https://citation.example.test/corrected"]
            messages.write_text(json.dumps({"messages": [message]}))
            edit = request(sock, standing_route + "/actions", {"action": "run_now", "idempotency_key": "edit"}, 202)
            changed, = current(standing_route, edit["id"], out, 1)
            assert changed["version"] == 2 and changed["item_id"] == original["item_id"]
            assert changed["watch"]["links"] == message["links"]
            messages.write_text('{"messages":[]}')
            absent = request(sock, standing_route + "/actions", {"action": "run_now", "idempotency_key": "absent"}, 202)
            assert current(standing_route, absent["id"], out, 0) == []

            for key, marker, count in (("invalid-withdrawal", "true", 0), ("withdrawal", True, 1)):
                removed = {"id": message["id"], "published": message["published"],
                           "state": {"deleted": marker}, "links": [link]}
                messages.write_text(json.dumps({"messages": [removed]}))
                deletion = request(sock, standing_route + "/actions",
                                   {"action": "run_now", "idempotency_key": key}, 202)
                results = current(standing_route, deletion["id"], out, count)
                if count:
                    withdrawn, = results
                    assert withdrawn["version"] == 3 and withdrawn["item_id"] == original["item_id"]
                    assert withdrawn["url"] == original["url"] and withdrawn["published_at"] == original["published_at"]
                    assert withdrawn["watch"]["change"] == "withdrawn"
                    assert withdrawn["title"] == "Withdrawn record" and not withdrawn["text"]
                    assert not withdrawn["watch"]["links"] and "key" not in withdrawn["provider_record"]["raw"]
                    assert "author" not in withdrawn and "thread" not in withdrawn
            for key, row in (("duplicate-withdrawal", removed), ("late-copy", message)):
                messages.write_text(json.dumps({"messages": [row]}))
                retry = request(sock, standing_route + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
                assert current(standing_route, retry["id"], out, 0) == []

        recipe = (root / "fixture.toml").read_text()
        test_page = recipe.split('[[sites]]\nsite_id = "channel-messages"', 1)[0]
        public_recipe = test_page.replace("pages.example.test", "discord.com").replace(
            "/public-page", "/servers/fixture")
        (root / "public.toml").write_text(public_recipe)
        (root / "synthetic.toml").write_text(test_page)
        mixed = public_recipe + '[[sites]]\nsite_id = "channel-messages"' + recipe.split(
            '[[sites]]\nsite_id = "channel-messages"', 1)[1]
        (root / "mixed.toml").write_text(mixed)
        (root / "private.toml").write_text(public_recipe.replace(
            "/servers/fixture/summary", "/channels/fixture"))
        (root / "signed-in.toml").write_text(public_recipe.replace(
            "[sites.extraction]", '[sites.cookies]\nsession = "fixture"\n[sites.extraction]'))
        (root / "unbound.toml").write_text(public_recipe.replace('terms_decision = "fixture-summary"\n', ""))
        replay_option = command.index("--replay")
        live = command[:replay_option] + command[replay_option + 2:]
        live[live.index("--state") + 1] = str(root / "live-state")
        live[live.index("--out") + 1] = str(root / "live-out")
        with service(live, sock):
            capabilities = request(sock, "capabilities")
            assert capabilities["discord_public_pages"] and not capabilities["discord_structured_replay"]
            request(sock, "configurations", {"id": "public", "mode": "standing", "recipe": "public"}, 201)
            for name in ("private", "signed-in", "unbound"):
                request(sock, "configurations", {"id": name, "mode": "standing", "recipe": name}, 400)
            synthetic = request(sock, "configurations",
                                {"id": "synthetic", "mode": "standing", "recipe": "synthetic"}, 409)
            assert synthetic["error"] == "discord_official_public_host_required"
            only_replay = request(sock, "configurations", {"id": "mixed", "mode": "standing", "recipe": "mixed"}, 409)
            assert only_replay["error"] == "discord_structured_replay_only"


def test_discord_public_messages(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        bodies = root / "bodies"
        bodies.mkdir()
        sock, state, out = (root / name for name in ("api.sock", "state", "out"))
        host = "public.example.test"
        page = f"https://{host}/servers/fixture-123"
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (root / "index.jsonl").write_text("".join(json.dumps({
            "url": url, "status": 200, "body": body, "headers": {"content-type": mime},
        }) + "\n" for url, body, mime in (
            (f"https://{host}/robots.txt", "robots", "text/plain"),
            (page, "messages", "text/html; charset=utf-8"),
        )))

        def write_page(citation, fragment="message-A"):
            (bodies / "messages").write_text(f'''
<head><base href="https://reference.example.test/discussion/"></head>
<main><a href="/channels/held">App navigation</a>
<article class="message">
  <time datetime="2026-12-11T00:05:00+00:00">time label</time>
  <a class="permalink" data-record="item-A" href="#{fragment}">Permalink</a>
  <div class="body">First public message <a href="{citation}">citation</a>
    <article class="message">
      <a class="permalink" data-record="item-B" href="/channels/held">Open in app</a>
      <div class="body">Second public message https://reference.example.test/plain</div>
    </article>
  </div>
</article>
<article class="message"><div class="body">Unidentifiable text</div></article>
</main>
''')

        original_link = "https://reference.example.test/discussion/first#context"
        correct_link = "https://reference.example.test/discussion/corrected#context"
        write_page("first#context")
        recipe = f'''schema = "ghimera.watch/2"
watch_id = "discord-public-messages"
record_source = "discord"
title = "Synthetic public Discord page"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "public-messages"
hosts = ["{host}"]
terms_decision = "public-fixture"
discord_public_paths = ["/servers/fixture-123"]
item_kind = "channel_message"
max_items_per_run = 1
seeds = [{{url = "{page}", kind = "item"}}]
[sites.extraction]
language = "en"
[sites.discord_messages]
row = ".message"
id_selector = ".permalink"
id_attribute = "data-record"
id_pattern = "^item-(?P<id>[A-Z])$"
body = ".body"
permalink = ".permalink"
published = "time[datetime]"
'''
        (root / "standing.toml").write_text(recipe)
        (root / "mission.toml").write_text(recipe.replace("max_items_per_run = 1", "max_items_per_run = 4"))
        (root / "decisions.toml").write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "public-fixture"
sources = ["discord"]
hosts = ["{host}"]
decision = "collect"
robots = "obey"
''')
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "discord"]

        def records(route, run_id, destination, expected, *, deferred=False):
            run = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"), lambda value: "receipt" in value)
            receipt = run["receipt"]
            assert run["state"] == "completed" and not receipt["refusals"], run
            assert receipt["feed"]["written"] == expected, receipt
            counts = receipt["sites"].get("public-messages", {})
            assert bool(counts.get("deferred")) == deferred
            return [
                json.loads(line)
                for batch in receipt["feed"]["batches"]
                for entry in batch["keys"]
                for line in gzip.decompress((destination / entry["key"]).read_bytes()).splitlines()
            ]

        with service(command, sock):
            assert request(sock, "capabilities")["discord_public_messages"]
            config = request(sock, "configurations", {"id": "standing", "mode": "standing", "recipe": "standing"}, 201)
            standing = request(sock, "collections", {"configuration_id": "standing", "revision": config["revision"],
                                                     "idempotency_key": "standing", "run_now": True}, 202)
            route = f"collections/{standing['id']}"
            original, = records(route, standing["active_run"], out, 1, deferred=True)
            assert original["provider_record"]["public_message_id"] == "A"
            assert original["url"] == page + "#message-A" and original["watch"]["links"] == [original_link]
            assert original["published_at"] == "2026-12-11T00:05:00+00:00"
            assert original["text"] == "First public message citation"

        write_page("corrected#context")
        with service(command, sock):
            def run_now(key, expected, deferred=False):
                action = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
                return records(route, action["id"], out, expected, deferred=deferred)

            second, = run_now("drain", 1, deferred=True)
            assert second["provider_record"]["public_message_id"] == "B"
            assert second["url"] == page and not second["published_at"]
            assert second["watch"]["links"] == ["https://reference.example.test/plain"]
            assert second["item_id"] != original["item_id"]
            corrected, = run_now("correct", 1, deferred=True)
            assert corrected["item_id"] == original["item_id"] and corrected["version"] == 2
            assert corrected["watch"]["links"] == [correct_link]
            assert not run_now("complete", 0)
            assert not run_now("same-page", 0)
            write_page("corrected#context", "message-A-updated")
            moved, = run_now("permalink-correction", 1, deferred=True)
            assert moved["item_id"] == original["item_id"] and moved["version"] == 3
            assert moved["url"] == page + "#message-A-updated" and moved["watch"]["links"] == [correct_link]

            config = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "mission",
                                                       "max_requests": 6, "max_seconds": 30}, 201)
            mission = request(sock, "collections", {"configuration_id": "mission", "revision": config["revision"],
                                                     "idempotency_key": "mission"}, 202)
            results = records(f"collections/{mission['id']}", mission["active_run"],
                              state / "missions" / mission["id"], 2)
            assert {row["provider_record"]["public_message_id"] for row in results} == {"A", "B"}
            mission_message, = (row for row in results if row["provider_record"]["public_message_id"] == "A")
            assert mission_message["watch"]["links"] == [correct_link]
            assert all(row["watch"]["extraction"] == "html_messages"
                       and "author" not in row and "thread" not in row and row["version"] == 1 for row in results)


def test_discord_public_pagination(binary, incumbent=None):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        bodies = root / "bodies"
        bodies.mkdir()
        sock, state, out = (root / name for name in ("api.sock", "state", "out"))
        origin = "https://public.example.test"
        first, second, third, other = (origin + path for path in (
            "/servers/archive-123", "/servers/archive-123/two", "/servers/archive-123/three", "/servers/other-456",
        ))
        excluded = first + "/excluded"
        (bodies / "robots").write_text("User-agent: *\nAllow: /\nDisallow: /servers/archive-123/excluded\n")
        replies = {"B": first + "#A", "C": excluded + "#A", "D": origin + "/channels/held"}
        for name, target in (("A", second), ("B", third), ("C", first), ("D", origin + "/channels/held")):
            reply = f'<a class="reply" data-parent="A" href="{replies[name]}">Reply reference</a>' if name in replies else ""
            (bodies / name).write_text(f'''
<article class="message" id="{name}" data-message-id="{name}">
    {reply}
    <p>Public message {name} <a href="https://citation.example.test/{name}">Reference</a></p>
</article>
<a class="next" href="{target}">Next</a>
''')

        def index(*, second_status=200, conditional=False):
            entries = [{"url": origin + "/robots.txt", "status": 200, "body": "robots",
                        "headers": {"content-type": "text/plain"}}]
            for name, url, status in (
                ("A", first, 304 if conditional else 200),
                ("B", second, 304 if conditional else second_status),
                ("C", third, 200),
                ("D", other, 200),
            ):
                entries.append({"url": url, "status": status, "body": name,
                                "headers": {"content-type": "text/html", "etag": f'"page-{name}"'}})
            (root / "index.jsonl").write_text("".join(json.dumps(entry) + "\n" for entry in entries))

        recipe = f'''schema = "ghimera.watch/2"
watch_id = "discord-pagination"
record_source = "discord"
title = "Synthetic Discord page traversal"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "public-pages"
hosts = ["public.example.test"]
terms_decision = "public-fixture"
discord_public_paths = ["/servers/archive-123", "/servers/other-456"]
item_kind = "channel_message"
max_pages_per_run = 1
max_items_per_run = 1
seeds = [{{url = "{first}", kind = "item"}}, {{url = "{other}", kind = "item"}}]
[sites.extraction]
language = "en"
[sites.discord_messages]
row = ".message"
id_attribute = "data-message-id"
body = "p"
next = ".next"
reply = ".reply"
reply_id_attribute = "data-parent"
'''
        (root / "standing.toml").write_text(recipe)
        (root / "mission.toml").write_text(recipe.replace("max_pages_per_run = 1", "max_pages_per_run = 4").replace(
            "max_items_per_run = 1", "max_items_per_run = 4"))
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "public-fixture"
sources = ["discord"]
hosts = ["public.example.test"]
decision = "collect"
robots = "obey"
''')
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "discord"]

        def check(route, run_id, destination, expected, reasons=(), not_modified=False, version=1):
            run = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"), lambda value: "receipt" in value)
            receipt = run["receipt"]
            assert run["state"] == "completed" and receipt["feed"]["written"] == len(expected), run
            assert [one["reason"] for one in receipt["refusals"]] == list(reasons), receipt
            counts = receipt["sites"]["public-pages"]
            assert bool(counts.get("message_page_not_modified")) == not_modified
            assert counts["message_pages_attempted"] <= (4 if destination != out else 1)
            rows = [
                json.loads(line)
                for batch in receipt["feed"]["batches"]
                for entry in batch["keys"]
                for line in gzip.decompress((destination / entry["key"]).read_bytes()).splitlines()
            ]
            assert sorted(row["provider_record"]["public_message_id"] for row in rows) == sorted(expected), rows
            for row in rows:
                assert row["version"] == version and "author" not in row, row
                message_id = row["provider_record"]["public_message_id"]
                assert row["watch"]["links"] == [f"https://citation.example.test/{message_id}"]
                assert row["thread"]["post_id"] == row["item_id"]
                if message_id == "B" and version == 1:
                    watch = row["watch"]["watch_id"]
                    parent = hashlib.sha256(f"{watch}\npublic-pages:discord-message:A".encode()).hexdigest()[:32]
                    assert row["thread"]["parent_id"] == f"discord.{watch}.{parent}"
                    assert row["thread"]["post_kind"] == "reply"
                    assert row["provider_record"]["public_reply"] == {"public_message_id": "A", "url": first + "#A"}
                else:
                    assert row["thread"] == {"post_id": row["item_id"]}
                    assert "public_reply" not in row["provider_record"]
            return rows

        def visited(root):
            root_id = hashlib.sha256(root.encode()).hexdigest()
            kind = f"discord_pagination:discord-pagination:public-pages:visited:{root_id}"
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                return {row[0] for row in db.execute("SELECT id FROM native_control WHERE kind=?", (kind,))}

        def page_ids(*urls):
            return {hashlib.sha256(url.encode()).hexdigest() for url in urls}

        index(second_status=502)
        with service([incumbent, *command[1:]] if incumbent else command, sock):
            capabilities = request(sock, "capabilities")
            assert capabilities["discord_public_pagination"] and capabilities["discord_public_replies"]
            config = request(sock, "configurations", {"id": "standing", "mode": "standing", "recipe": "standing"}, 201)
            start = request(sock, "collections", {"configuration_id": "standing", "revision": config["revision"],
                                                   "idempotency_key": "standing", "run_now": True}, 202)
            standing = f"collections/{start['id']}"
            check(standing, start["active_run"], out, "A")
            assert visited(first) == page_ids(first)

        def revisit(name, expected="", reasons=(), not_modified=False):
            action = request(sock, standing + "/actions", {"action": "run_now", "idempotency_key": name}, 202)
            return check(standing, action["id"], out, expected, reasons, not_modified)

        with service([incumbent, *command[1:]] if incumbent else command, sock):
            revisit("other-root", "D", ("discord_next_page_out_of_scope",))
            revisit("failed-hop", reasons=("discord_page_unavailable",))
            assert visited(first) == page_ids(first)  # The other root and a failed continuation keep this pass open.

        index()
        with service(command, sock):
            revisit("other-first")
            assert not visited(other)
            before, = revisit("retry-second", "B")
            revisit("other-again")
            assert visited(first) == page_ids(first, second)

        with service(command, sock):
            revisit("cycle", "C", ("discord_pagination_cycle",))
            assert not visited(first)
            revisit("other-before-new-sweep")

        index(conditional=True)
        with service(command, sock):
            revisit("conditional-root", not_modified=True)
            revisit("other-during-sweep")
            revisit("conditional-second", not_modified=True)
            revisit("other-before-third")
            assert visited(first) == page_ids(first, second)
            revisit("third-cached", reasons=("discord_pagination_cycle",))
            assert not visited(first)

        index()
        with service(command, sock):
            config = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "mission",
                                                       "max_requests": 8, "max_seconds": 30}, 201)
            mission = request(sock, "collections", {"configuration_id": "mission", "revision": config["revision"],
                                                     "idempotency_key": "mission"}, 202)
            check(f"collections/{mission['id']}", mission["active_run"], state / "missions" / mission["id"], "ADBC",
                  ("discord_next_page_out_of_scope", "discord_pagination_cycle"))

            # Changing only the explicit reply target to a private route retracts the relationship.
            (bodies / "B").write_text((bodies / "B").read_text().replace(replies["B"], replies["D"]))
            revisit("other-before-reply-edit")
            revisit("root-before-reply-edit")
            revisit("other-after-root")
            action = request(sock, standing + "/actions", {"action": "run_now", "idempotency_key": "edit-reply"}, 202)
            changed, = check(standing, action["id"], out, "B", version=2)
            assert changed["item_id"] == before["item_id"] and changed["text"] == before["text"]


def test_discord_public_redirect_keeps_validators_with_their_page(binary, incumbent=None):
    origin = "https://public.example.test"
    page = origin + "/servers/fixture-123"
    expected_refusals = {
        "paginated": "discord_page_unavailable", "messages": "item_unavailable",
        "summary": "item_unavailable", "listing": "list_unavailable",
    }
    for variant, mode in (("paginated", "standing"), ("paginated", "mission"),
                          ("messages", "standing"), ("summary", "standing"), ("listing", "mission")):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, out = (root / name for name in ("api.sock", "state", "out"))
            bodies = root / "bodies"
            bodies.mkdir()
            (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
            (bodies / "empty").write_text("")
            seed = "list" if variant == "listing" else "item"
            kind = "channel_message" if variant in ("paginated", "messages") else "channel_summary"
            mapping = '''
[sites.discord_messages]
row = "article"
id_attribute = "data-id"
body = "p"
''' if kind == "channel_message" else ""
            if variant == "paginated":
                mapping += 'next = "a.next"\n'
            (root / "watch.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "discord-redirect"
record_source = "discord"
title = "Synthetic public pages"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "public"
hosts = ["public.example.test"]
terms_decision = "fixture"
discord_public_paths = ["/servers/fixture-123"]
item_kind = "{kind}"
max_pages_per_run = 1
max_items_per_run = 4
seeds = [{{url = "{page}", kind = "{seed}"}}]
follow = ["/story$"]
[sites.extraction]
language = "en"
{mapping}''')
            (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture"
sources = ["discord"]
hosts = ["public.example.test"]
decision = "collect"
robots = "obey"
''')

            def publish(label, *, status=200, destination="", continuation=False):
                entries = [{"url": origin + "/robots.txt", "status": 200, "body": "robots",
                            "headers": {"content-type": "text/plain"}}]

                def reply(url, code, body, **headers):
                    entries.append({"url": url, "status": code, "body": body,
                                    "headers": {"content-type": "text/html", "etag": '"same"', **headers}})

                target = f"{page}/{destination}/" if destination else page
                if destination:
                    reply(page, 302, "empty", location=target)
                link = f"https://citations.example.test/{label}"
                content = f'<article data-id="A"><h1>Public message</h1><p>Text <a href="{link}">source</a></p></article>'
                if variant == "listing" and destination:
                    (bodies / "story").write_text(content)
                    reply(target + "story", 200, "story")
                    content = '<a href="story">Story</a>'
                elif continuation and variant == "paginated":
                    (bodies / "next").write_text(
                        f'<article data-id="{label}-next"><p>Next <a href="{link}">source</a></p></article>'
                    )
                    content += f'<a class="next" href="{target}next">Next</a>'
                    reply(target + "next", 200, "next")
                (bodies / "page").write_text(content)
                reply(target, status, "page")
                (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in entries))

            command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                       "--out", str(out), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                       "--allow-sources", "discord"]

            def finish(run_id):
                response = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                      lambda value: bool(value.get("receipt")))
                return response["receipt"]

            def trigger(name):
                if mode == "mission":
                    run = request(sock, route + "/rounds", {"round_id": name, "resume_recipe": True}, 202)
                else:
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": name}, 202)
                return finish(run["id"])

            def delivered(receipt):
                return [json.loads(line) for batch in receipt["feed"]["batches"] for entry in batch["keys"]
                        for line in gzip.decompress((folder / entry["key"]).read_bytes()).splitlines()]

            publish("old", destination="old", continuation=True)
            first_command = [incumbent, *command[1:]] if incumbent else command
            with service(first_command, sock):
                budget = {"max_requests": 40, "max_seconds": 90} if mode == "mission" else {}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "watch", **budget}, 201)
                options = {"await_rounds": True, "defer_initial_run": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                             "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                folder = out if mode == "standing" else state / "missions" / collection["id"]
                initial = trigger("initial") if mode == "mission" else finish(collection["active_run"])
                old, = delivered(initial)
                if variant == "paginated":
                    old_continuation, = delivered(trigger("old-continuation"))
                    assert old_continuation["provider_record"]["public_message_id"] == "old-next"

            publish("unexpected", status=304)
            with service(command, sock):
                bad = trigger("unbound-304")
                assert bad["feed"]["written"] == 0, bad
                assert [row["reason"] for row in bad["refusals"]] == [expected_refusals[variant]], (variant, mode, bad)

            publish("new", destination="new", continuation=True)
            with service(command, sock):
                new, = delivered(trigger("replacement"))
                assert new["watch"]["links"] == ["https://citations.example.test/new"]
                if variant == "listing":
                    assert new["url"] == page + "/new/story" and new["version"] == 1
                else:
                    assert new["item_id"] == old["item_id"] and new["version"] == 2
                if variant == "paginated":
                    replacement, = delivered(trigger("new-continuation"))
                    assert replacement["provider_record"]["public_message_id"] == "new-next"
                if mode == "mission":
                    assert not list(out.rglob("*.items.jsonl.gz"))

            if variant == "listing":
                continue
            publish("direct")
            with service(command, sock):
                assert trigger("direct-observation")["feed"]["written"] == 1
            publish("redirected", status=304, destination="later")
            with service(command, sock):
                bad = trigger("redirected-304")
                assert not delivered(bad)
                assert [row["reason"] for row in bad["refusals"]] == [expected_refusals[variant]], bad
            publish("direct", status=304)
            with service(command, sock):
                unchanged = trigger("valid-304")
                assert not delivered(unchanged) and not unchanged["refusals"], unchanged


def test_discord_public_exclusions_cover_resumed_redirects(binary, incumbent=None):
    origin = "https://public.example.test"
    scope = origin + "/servers/fixture-123"
    start_page = scope + "/index"
    relay = scope + "/relay"
    excluded = scope + "/excluded"
    permitted = scope + "/permitted"
    citation = "https://citation.example.test/source"
    recipe = f'''schema = "ghimera.watch/2"
watch_id = "discord-stop"
record_source = "discord"
title = "Synthetic public pages"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "public"
hosts = ["public.example.test"]
terms_decision = "fixture"
discord_public_paths = ["/servers/fixture-123"]
item_kind = "channel_message"
max_pages_per_run = 1
max_items_per_run = 4
seeds = [{{url = "{start_page}", kind = "item"}}]
stop = ['/excluded(?:[/?]|$)']
[sites.extraction]
language = "en"
[sites.discord_messages]
row = "article"
id_attribute = "data-id"
body = "p"
next = "a.next"
permalink = "a.permalink"
reply = "a.reply"
reply_id_attribute = "data-parent"
'''

    for mode in ("standing", "mission"):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, out = (root / name for name in ("api.sock", "state", "out"))
            bodies = root / "bodies"
            bodies.mkdir()
            (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
            (bodies / "empty").write_text("")
            (bodies / "start").write_text(
                f'<article data-id="A"><p>Public opening</p></article><a class="next" href="{relay}">Next</a>'
            )
            (bodies / "excluded").write_text('<article data-id="excluded"><p>Excluded fixture text</p></article>')
            (bodies / "permitted").write_text(f'''
<article data-id="B">
  <a class="permalink" href="{excluded}#B">Excluded permalink</a>
  <a class="reply" data-parent="A" href="{excluded}#A">Excluded reply target</a>
  <p>Public response <a href="{citation}">Citation</a></p>
</article><a class="next" href="{excluded}">Excluded next page</a>
''')
            (root / "watch.toml").write_text(recipe)
            (root / "excluded.toml").write_text(recipe.replace(start_page, excluded))
            (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture"
sources = ["discord"]
hosts = ["public.example.test"]
decision = "collect"
robots = "obey"
''')

            def publish(destination):
                entries = [
                    {"url": origin + "/robots.txt", "status": 200, "body": "robots",
                     "headers": {"content-type": "text/plain"}},
                    {"url": relay, "status": 302, "body": "empty", "headers": {"location": destination}},
                ]
                for url, name in ((start_page, "start"), (excluded, "excluded"), (permitted, "permitted")):
                    entries.append({"url": url, "status": 200, "body": name,
                                    "headers": {"content-type": "text/html"}})
                (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in entries))

            command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                       "--out", str(out), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                       "--allow-sources", "discord"]

            def finish(run_id):
                run = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                 lambda value: bool(value.get("receipt")))
                return run["receipt"]

            def trigger(name):
                if mode == "mission":
                    run = request(sock, route + "/rounds", {"round_id": name, "resume_recipe": True}, 202)
                else:
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": name}, 202)
                return finish(run["id"])

            publish(excluded)
            first_command = [incumbent, *command[1:]] if incumbent else command
            with service(first_command, sock):
                budget = {"max_requests": 30, "max_seconds": 90} if mode == "mission" else {}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "watch", **budget}, 201)
                options = {"await_rounds": True, "defer_initial_run": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                             "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                first = trigger("opening") if mode == "mission" else finish(collection["active_run"])
                assert first["feed"]["written"] == 1 and not first["refusals"], first

            with service(command, sock):
                stopped = trigger("excluded-redirect")
                assert stopped["feed"]["written"] == 0, (mode, stopped)
                assert [row["reason"] for row in stopped["refusals"]] == ["discord_public_page_out_of_scope"], stopped
                assert stopped["refusals"][0]["url"] == excluded
                hosts = {host["host"]: host["requests"] for host in stopped["hosts"]}
                assert hosts == {"public.example.test": 2}, stopped  # robots.txt and the saved relay
                request(sock, "configurations", {"id": "excluded", "mode": mode, "recipe": "excluded", **budget}, 400)
                if mode == "mission":
                    refused = request(sock, route + "/rounds", {"round_id": "excluded-lead",
                                      "leads": [{"site_id": "public", "url": excluded}]}, 403)
                    assert refused["error"] == "lead_out_of_scope"

            publish(permitted)
            with service(command, sock):
                recovered = trigger("permitted-redirect")
                assert recovered["feed"]["written"] == 1 and not recovered["refusals"], recovered
                folder = state / "missions" / collection["id"] if mode == "mission" else out
                rows = [json.loads(line) for path in folder.rglob("*.items.jsonl.gz")
                        for line in gzip.decompress(path.read_bytes()).splitlines()]
                messages = {row["provider_record"]["public_message_id"]: row for row in rows}
                assert len(rows) == 2 and set(messages) == {"A", "B"}
                assert messages["B"]["url"] == permitted and messages["B"]["watch"]["links"] == [citation]
                assert messages["B"]["thread"] == {"post_id": messages["B"]["item_id"]}
                assert "public_reply" not in messages["B"]["provider_record"]
                if mode == "mission":
                    assert not list(out.rglob("*.items.jsonl.gz"))


def test_youtube_atom(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock = root / "api.sock"
        recipes = root / "recipes"
        recipes.mkdir()

        def channel(site, channel_id, count):
            return f"""
[[sites]]
site_id = "{site}"
hosts = ["video.example.test"]
max_items_per_run = {count}
[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/{site}"
[sites.seeds.youtube_atom]
channel_id = "{channel_id}"
canonical_origin = "https://video.example.test"
"""

        def recipe(name, sites):
            return f'''schema = "ghimera.watch/2"
watch_id = "{name}"
title = "Channel fixture"
record_source = "youtube"
schedule = "0 0 29 2 *"
''' + sites

        (recipes / "watch.toml").write_text(recipe("watch", channel("recent", "channel-a", 1)))
        (recipes / "job.toml").write_text(recipe(
            "job", channel("wrong", "wrong-channel", 2) + channel("recent", "channel-a", 2),
        ))
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.youtube"
sources = ["youtube"]
hosts = ["video.example.test"]
decision = "collect"
robots = "obey"
''')
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)

        def entry(video_id, title, views):
            return f'''<entry><y:videoId>{video_id}</y:videoId><y:channelId>channel-a</y:channelId>
  <title>{title}</title><published>2026-12-02T10:15:00Z</published>
  <author><name>Synthetic &amp; Company</name></author>
  <link rel="alternate" href="https://unexpected.example.test/other" />
  <m:group><m:description>Coverage (https://linked.example.test/note?a=1&amp;b=2).</m:description>
    <m:community><m:statistics views="{views}" /></m:community></m:group></entry>'''

        def feed(*entries):
            return '''<feed xmlns="http://www.w3.org/2005/Atom"
                xmlns:y="http://www.youtube.com/xml/schemas/2015" xmlns:m="http://search.yahoo.com/mrss/">
                <y:channelId>channel-a</y:channelId>''' + "".join(entries) + "</feed>"

        original = feed(entry("video-first", "First", 77), entry("video-second", "Second", 91))
        (bodies / "recent").write_text(original)
        (bodies / "wrong").write_text(original)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (replay / "index.jsonl").write_text("".join(json.dumps({
            "url": "https://video.example.test/" + path, "status": 200, "body": body,
            "headers": {"content-type": kind, "etag": '"fixture"'},
        }) + "\n" for path, body, kind in (
            ("robots.txt", "robots", "text/plain"), ("recent", "recent", "application/atom+xml"),
            ("wrong", "wrong", "application/atom+xml"),
        )))
        command = [
            binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(root / "state"),
            "--out", str(root / "out"), "--replay", str(replay), "--allow-sources", "youtube",
            "--decisions", str(decisions), "--workers", "1",
        ]

        def start(name, mode):
            configuration = {"id": name, "recipe": name, "mode": mode}
            options = {"run_now": True} if mode == "standing" else {}
            if mode == "mission":
                configuration.update(max_requests=3, max_seconds=60)
            config = request(sock, "configurations", configuration, 201)
            result = request(sock, "collections", {**options, "configuration_id": name,
                             "revision": config["revision"], "idempotency_key": "start-" + name}, 202)
            return "collections/" + result["id"]

        def latest(path):
            wait_until(lambda: request(sock, path), lambda value: "active_run" not in value)
            run = max(request(sock, path + "/runs")["items"], key=lambda row: row["id"])
            return request(sock, f"{path}/runs/{run['id']}")["receipt"]

        def poll(path, key):
            request(sock, path + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
            return latest(path)

        def items(directory):
            result = []
            for batch in directory.rglob("*.items.jsonl.gz"):
                with gzip.open(batch, "rt", encoding="utf-8") as stream:
                    result.extend(json.loads(line) for line in stream)
            return result

        with service(command, sock):
            assert "youtube_atom" in request(sock, "capabilities")["seeds"]
            watch = start("watch", "standing")
            first = latest(watch)
            assert first["feed"]["written"] == 1 and first["sites"]["recent"]["deferred"] == 1, first
        (bodies / "recent").write_text("the provider has already rolled this page forward")
        with service(command, sock):
            resumed = poll(watch, "finish-saved-page")
            assert resumed["feed"]["written"] == 1 and not resumed["hosts"], resumed
            assert len({item["engagement"]["captured_at"] for item in items(root / "out")}) == 1
            (bodies / "recent").write_text(feed(entry("video-first", "First", 88), entry("video-second", "Second", 91)))
            assert poll(watch, "views-only-change")["feed"]["written"] == 0
            (bodies / "recent").write_text(feed(entry("video-first", "First corrected", 88)))
            assert poll(watch, "corrected-video")["feed"]["written"] == 1

            (bodies / "recent").write_text(original)
            job = start("job", "mission")
            mission = latest(job)
            assert mission["feed"]["written"] == 2, mission
            assert [one["reason"] for one in mission["refusals"]] == ["list_unreadable"], mission
            assert request(sock, job)["state"] == "completed"
            assert {item["item_id"] for item in items(root / "state" / "missions")} == {"video-first", "video-second"}

            delivered = items(root / "out")
            assert {(item["item_id"], item["version"]) for item in delivered} == {
                ("video-first", 1), ("video-first", 2), ("video-second", 1),
            }
            first = next(item for item in delivered if item["title"] == "First")
            assert first["url"] == "https://video.example.test/watch?v=video-first"
            assert first["author"] == {"id": "channel-a", "name": "Synthetic & Company", "scope": "youtube"}
            assert first["thread"] == {"post_id": "video-first", "post_kind": "video"}
            assert first["community"]["url"] == "https://video.example.test/channel/channel-a"
            assert first["media"] == {"id": "video-first", "kind": "video", "url": first["url"]}
            assert first["engagement"]["views"] == 77 and first["collected_via"] == "watchlist"
            assert first["provider_record"]["kind"] == "youtube#feedEntry"
            assert first["watch"]["links"] == ["https://linked.example.test/note?a=1&b=2"]


def test_youtube_comments(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock = root / "api.sock"
        recipes = root / "recipes"
        recipes.mkdir()

        def recipe(name, limit, offset, quota_scope):
            return f'''schema = "ghimera.watch/2"
watch_id = "{name}"
title = "YouTube comments fixture"
record_source = "youtube"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1.0
max_delay_seconds = 1.0
[[sites]]
site_id = "channel"
hosts = ["video.example.test", "api.example.test"]
[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/feed"
[sites.seeds.youtube_atom]
channel_id = "channel-a"
canonical_origin = "https://video.example.test"
[sites.seeds.youtube_atom.comments]
threads_url = "https://api.example.test/threads"
replies_url = "https://api.example.test/replies"
terms_decision = "fixture.api"
offsets_seconds = [{offset}]
items_per_run = {limit}
pages_per_visit = 3
reply_pages_per_visit = 4
[sites.seeds.youtube_atom.comments.api]
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
credential_env = "GHIMERA_TEST_YOUTUBE_CREDENTIAL"
credential_header = "X-Api-Key"
quota_scope = "{quota_scope}"
quota_timezone = "America/Los_Angeles"
daily_units = 40
reserve_units = 3
quota_error_path = "error.errors[].reason"
quota_errors = ["quotaExceeded"]
'''

        (recipes / "standing.toml").write_text(recipe("standing", 1, 0, "watch").replace(
            "offsets_seconds = [0]", "offsets_seconds = [0, 1]"))
        (recipes / "mission.toml").write_text(recipe("mission", 2, 3600, "job"))
        (recipes / "quota.toml").write_text(recipe("quota", 20, 0, "limited"))
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.atom"
sources = ["youtube"]
hosts = ["video.example.test"]
decision = "collect"
robots = "obey"
[[decision]]
id = "fixture.api"
sources = ["youtube"]
hosts = ["api.example.test"]
decision = "collect"
robots = "api_terms"
''')
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "feed").write_text('''<feed xmlns="http://www.w3.org/2005/Atom"
  xmlns:y="http://www.youtube.com/xml/schemas/2015"><entry><y:videoId>video-a</y:videoId>
  <title>The recording</title><author><name>Channel Name</name></author></entry></feed>''')

        def comment(identity, text, parent=None):
            return {"id": identity, "snippet": {"textOriginal": text, "videoId": "video-a",
                    "authorChannelId": {"value": "actor-a"}, "authorDisplayName": "@viewer",
                    "publishedAt": "2026-12-01T05:00:00Z", "updatedAt": "2026-12-01T05:00:00Z",
                    "likeCount": 2, **({"parentId": parent} if parent else {})}}

        top = comment("top", "See (https://linked.example.test/report).")
        inline = comment("top.inline", "Inline reply", "top")
        thread = {"id": "thread-x", "snippet": {"videoId": "video-a", "topLevelComment": top, "totalReplyCount": 3},
                  "replies": {"comments": [inline]}}
        first = json.dumps({"items": [thread], "nextPageToken": "next/+"})
        (bodies / "thread-first").write_text(first)
        (bodies / "thread-next").write_text(json.dumps({"items": [{"snippet": {
            "topLevelComment": comment("second", "Second top-level comment")}}]}))
        (bodies / "replies-first").write_text(json.dumps({"items": [inline, comment("top.more", "More", "top")],
                                                         "nextPageToken": "reply/+"}))
        (bodies / "replies-next").write_text(json.dumps({"items": [comment("top.last", "Last", "top")]}))
        (bodies / "quota").write_text('{"error":{"errors":[{"reason":"quotaExceeded"}]}}')
        threads = "https://api.example.test/threads?part=snippet%2Creplies&videoId=video-a&order=time&maxResults=100&textFormat=plainText"
        replies = "https://api.example.test/replies?part=snippet&parentId=top&maxResults=100&textFormat=plainText"

        def tape(quota=False):
            routes = (
                ("https://video.example.test/robots.txt", "robots", "text/plain", 200),
                ("https://video.example.test/feed", "feed", "application/atom+xml", 200),
                (threads, "quota" if quota else "thread-first", "application/json", 403 if quota else 200),
                (threads + "&pageToken=next%2F%2B", "thread-next", "application/json", 200),
                (replies, "replies-first", "application/json", 200),
                (replies + "&pageToken=reply%2F%2B", "replies-next", "application/json", 200),
            )
            (replay / "index.jsonl").write_text("".join(json.dumps({
                "url": url, "status": status, "body": body, "headers": {"content-type": media},
            }) + "\n" for url, body, media, status in routes))

        tape()
        command = [
            binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(root / "state"),
            "--out", str(root / "out"), "--replay", str(replay), "--allow-sources", "youtube",
            "--decisions", str(decisions), "--workers", "1",
        ]

        def start(name, mode):
            config = {"id": name, "recipe": name, "mode": mode}
            options = {"run_now": True} if mode == "standing" else {"await_rounds": True}
            if mode == "mission":
                config.update(max_requests=16, max_seconds=60)
            configured = request(sock, "configurations", config, 201)
            result = request(sock, "collections", {**options, "configuration_id": name,
                             "revision": configured["revision"], "idempotency_key": "start-" + name}, 202)
            return "collections/" + result["id"]

        def latest(path):
            wait_until(lambda: request(sock, path), lambda value: "active_run" not in value)
            run = max(request(sock, path + "/runs")["items"], key=lambda row: row["id"])
            return request(sock, f"{path}/runs/{run['id']}")["receipt"]

        def poll(path, key):
            request(sock, path + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
            return latest(path)

        def items(directory):
            result = []
            for batch in directory.rglob("*.items.jsonl.gz"):
                with gzip.open(batch, "rt", encoding="utf-8") as stream:
                    result.extend(json.loads(line) for line in stream)
            return result

        credential = "fixture-credential-kept-out-of-records"
        with patch.dict(os.environ, {"GHIMERA_TEST_YOUTUBE_CREDENTIAL": credential}):
            with service(command, sock):
                assert request(sock, "capabilities")["youtube_comment_visits"]
                standing = start("standing", "standing")
                initial = latest(standing)
                assert initial["feed"]["written"] == 2 and initial["sites"]["channel"]["youtube_comments_pending"] == 1, initial
            # The provider no longer has the page the collector saved.
            (bodies / "thread-first").write_text("no longer available")
            with service(command, sock):
                resumed = poll(standing, "resume-page")
                assert resumed["feed"]["written"] == 1 and all(h["host"] != "api.example.test" for h in resumed["hosts"]), resumed
                (bodies / "thread-first").write_text(first)
                for cursor in ("first-replies", "second-replies", "more-threads"):
                    rec = poll(standing, cursor)
                    assert rec["feed"]["written"] == 1, rec
                assert poll(standing, "done")["feed"]["written"] == 0
                edited = json.loads(first)
                item = edited["items"][0]["snippet"]["topLevelComment"]["snippet"]
                item["textOriginal"] += " Edited."
                item["updatedAt"] = "2026-12-01T06:00:00Z"
                (bodies / "thread-first").write_text(json.dumps(edited))
                assert poll(standing, "edited-top")["feed"]["written"] == 1
                assert poll(standing, "revisit-finished")["feed"]["written"] == 0
                (bodies / "thread-first").write_text(first)
                standing_items = items(root / "out")
                assert len(standing_items) == 7
                rows = {row["item_id"]: row for row in standing_items if row["version"] == 1}
                assert [(row["item_id"], row["text"]) for row in standing_items if row["version"] == 2] == [
                    ("top", rows["top"]["text"] + " Edited."),
                ]
                assert rows["top"]["thread"]["parent_id"] == "video-a"
                assert rows["top"]["watch"]["links"] == ["https://linked.example.test/report"]
                assert rows["top"]["engagement"]["replies"] == 3
                assert rows["top"]["community"]["name"] == "Channel Name"
                assert "replies" not in rows["top"]["provider_record"]
                for key in ("top.inline", "top.more", "top.last"):
                    assert rows[key]["thread"] == {"post_id": key, "parent_id": "top", "root_id": "video-a", "post_kind": "reply"}
                    assert rows[key]["author"]["id"] == "actor-a"
                assert credential not in json.dumps(standing_items) and "pageToken" not in json.dumps(standing_items)

                mission = start("mission", "mission")
                assert latest(mission)["feed"]["written"] == 3
                for round_id, expected in (("reply-round", 2), ("more-threads", 1), ("done", 0)):
                    payload = {"round_id": round_id, "resume_recipe": True}
                    queued = request(sock, mission + "/rounds", payload, 202)
                    assert latest(mission)["feed"]["written"] == expected
                    assert request(sock, mission + "/rounds", payload, 202) == queued
                assert {row["item_id"] for row in items(root / "state" / "missions")} == set(rows)
                assert len(items(root / "out")) == 7

            tape(quota=True)
            with service(command, sock):
                quota = start("quota", "standing")
                held = latest(quota)
                assert held["feed"]["written"] == 1, held
                assert [row["reason"] for row in held["refusals"]] == ["api_quota_deferred"], held
            # Replay advances its own clock between requests. Let real time pass beyond that visit before reopening it.
            finished = datetime.fromisoformat(held["finished_at"])
            time.sleep(max(0, (finished - datetime.now(timezone.utc)).total_seconds()))
            tape()
            with service(command, sock):
                held = poll(quota, "quota-stays-held")
                assert held["feed"]["written"] == 0 and all(h["host"] != "api.example.test" for h in held["hosts"]), held
                assert [row["reason"] for row in held["refusals"]] == ["api_quota_deferred"], held

            capped_command = [*command, "--daily-cap", "2", "--youtube-comment-daily-cap", "1"]
            capped_command[command.index("--state") + 1] = str(root / "cap-state")
            capped_command[command.index("--out") + 1] = str(root / "cap-out")
            with service(capped_command, sock):
                capped = start("standing", "standing")
                initial = latest(capped)
                assert initial["feed"]["written"] == 2, initial
                [comments] = [b for b in initial["feed"]["batches"] if b.get("stream") == "youtube_comments"]
                assert comments["written_today"] == comments["daily_cap"] == 1, comments
                payload = (bodies / "feed").read_text()
                (bodies / "feed").write_text(payload.replace("</feed>",
                    "<entry><y:videoId>video-b</y:videoId><title>Next video</title></entry></feed>"))
                subsequent = poll(capped, "comment-cap-held")
                assert subsequent["feed"]["written"] == 1 and all(h["host"] != "api.example.test" for h in subsequent["hosts"]), subsequent
                assert subsequent["sites"]["channel"]["youtube_comment_delivery_deferred"] == 1
                assert {row["item_id"] for row in items(root / "cap-out")} == {"top", "video-a", "video-b"}


def test_youtube_video_enrichment(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock = root / "api.sock"
        recipes = root / "recipes"
        recipes.mkdir()

        def site(channel):
            return f'''
[[sites]]
site_id = "channel-{channel}"
hosts = ["video.example.test", "api.example.test"]
[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/{channel}"
[sites.seeds.youtube_atom]
channel_id = "channel-{channel}"
canonical_origin = "https://video.example.test"
[sites.seeds.youtube_atom.enrichment]
videos_url = "https://api.example.test/videos"
channels_url = "https://api.example.test/channels"
terms_decision = "fixture.api"
[sites.seeds.youtube_atom.enrichment.api]
credential_env = "GHIMERA_TEST_YOUTUBE_CREDENTIAL"
credential_header = "X-Api-Key"
quota_scope = "videos-project"
quota_timezone = "America/Los_Angeles"
daily_units = 40
quota_error_path = "error.errors[].reason"
quota_errors = ["quotaExceeded"]
'''

        for name in ("standing", "mission"):
            (recipes / f"{name}.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "{name}"
title = "YouTube enrichment fixture"
record_source = "youtube"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1.0
max_delay_seconds = 1.0
max_retries = 0
''' + site("a") + site("b"))
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.atom"
sources = ["youtube"]
hosts = ["video.example.test"]
decision = "collect"
robots = "obey"
[[decision]]
id = "fixture.api"
sources = ["youtube"]
hosts = ["api.example.test"]
decision = "collect"
robots = "api_terms"
''')
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")

        def atom(channel, *videos, title="Atom title"):
            entries = "".join(f'''<entry><y:videoId>{video}</y:videoId><title>{title}</title>
                <published>2026-12-01T05:00:00Z</published></entry>''' for video in videos)
            return f'''<feed xmlns="http://www.w3.org/2005/Atom" xmlns:y="http://www.youtube.com/xml/schemas/2015">
                 <y:channelId>channel-{channel}</y:channelId>{entries}</feed>'''

        (bodies / "feed-a").write_text(atom("a", "video-a1", "video-a2"))
        (bodies / "feed-b").write_text(atom("b", "video-b1"))
        (bodies / "channels").write_text(json.dumps({"items": [
            {"id": "channel-a", "snippet": {"country": "JP"}, "statistics": {"subscriberCount": "180"}},
            {"id": "channel-b", "snippet": {"country": "PH"},
             "statistics": {"subscriberCount": "250", "hiddenSubscriberCount": True}},
        ]}))

        def video(channel, identity, broadcast="none"):
            return {"kind": "youtube#video", "id": identity, "snippet": {
                "channelId": f"channel-{channel}", "channelTitle": f"Channel {channel}",
                "title": f"Full {identity}", "description": "Coverage at https://linked.example.test/report.",
                "defaultAudioLanguage": "ja-JP", "defaultLanguage": "en", "liveBroadcastContent": broadcast,
                "publishedAt": "2026-12-01T05:00:00Z",
            }, "contentDetails": {"duration": "P1DT1H2M3S" if broadcast == "none" else "PT0S"},
                "statistics": {"viewCount": "1200", "likeCount": "17", "commentCount": "5"},
                "recordingDetails": {"location": {"latitude": 35.0, "longitude": 139.0}}}

        (bodies / "videos-a").write_text(json.dumps({"items": [
            video("a", "video-a1"), video("a", "video-a2", "upcoming"), video("a", "unrequested"),
        ]}))
        (bodies / "videos-b").write_text(json.dumps({"items": [video("b", "video-b1")]}))
        (bodies / "outage").write_text('{"error":{"code":502}}')
        channels_url = "https://api.example.test/channels?part=snippet%2Cstatistics&id=channel-a%2Cchannel-b&maxResults=50"
        videos_url = "https://api.example.test/videos?part=snippet%2Cstatistics%2CrecordingDetails%2CcontentDetails&id="

        def tape(a_failure=False, b_failure=False):
            routes = [("https://video.example.test/robots.txt", "robots", "text/plain", 200),
                      ("https://video.example.test/a", "feed-a", "application/atom+xml", 200),
                      ("https://video.example.test/b", "feed-b", "application/atom+xml", 200),
                      (channels_url, "channels", "application/json", 200),
                      (videos_url + "video-a1%2Cvideo-a2", "outage" if a_failure else "videos-a", "application/json", 502 if a_failure else 200),
                      (videos_url + "video-b1", "outage" if b_failure else "videos-b", "application/json", 502 if b_failure else 200)]
            (replay / "index.jsonl").write_text("".join(json.dumps({
                "url": url, "status": status, "body": body, "headers": {"content-type": media},
            }) + "\n" for url, body, media, status in routes))

        command = [binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(replay), "--allow-sources", "youtube",
                   "--decisions", str(decisions), "--workers", "1"]

        def start(name, mode):
            config = {"id": name, "recipe": name, "mode": mode}
            options = {"run_now": True} if mode == "standing" else {}
            if mode == "mission":
                config.update(max_requests=8, max_seconds=60)
            chosen = request(sock, "configurations", config, 201)
            collection = request(sock, "collections", {**options, "configuration_id": name,
                                 "revision": chosen["revision"], "idempotency_key": "start-" + name}, 202)
            return "collections/" + collection["id"]

        def latest(path):
            wait_until(lambda: request(sock, path), lambda value: "active_run" not in value)
            run = max(request(sock, path + "/runs")["items"], key=lambda row: row["id"])
            return request(sock, f"{path}/runs/{run['id']}")["receipt"]

        def rows_at(directory):
            result = {}
            for batch in directory.rglob("*.items.jsonl.gz"):
                with gzip.open(batch, "rt", encoding="utf-8") as stream:
                    for line in stream:
                        row = json.loads(line)
                        result[row["item_id"], row["version"]] = row
            return result

        credential = "fixture-video-api-header-token"
        tape(b_failure=True)
        with patch.dict(os.environ, {"GHIMERA_TEST_YOUTUBE_CREDENTIAL": credential}):
            with service(command, sock):
                assert request(sock, "capabilities")["youtube_video_enrichment"]
                standing = start("standing", "standing")
                initial = latest(standing)
                assert initial["feed"]["written"] == 3, initial
                assert initial["sites"]["channel-a"]["youtube_channel_batches"] == 1
                assert initial["sites"]["channel-a"]["youtube_video_batches"] == 1
                assert [fault["reason"] for fault in initial["refusals"]] == ["api_page_unavailable"]
                cooked = rows_at(root / "out")
                complete = cooked["video-a1", 1]
                assert complete["title"] == "Full video-a1" and complete["watch"]["extraction"] == "youtube_videos"
                assert complete["language"] == "ja-JP" and complete["author"]["location_text"] == "JP"
                assert complete["reach"]["value"] == complete["author"]["followers"] == 180
                assert complete["engagement"]["views"] == 1200 and complete["place"] == {"lat": 35.0, "lon": 139.0}
                assert complete["watch"]["links"] == ["https://linked.example.test/report"]
                assert complete["media"]["duration_s"] == 90123 and complete["media"]["has_audio"] is True
                assert cooked["video-a2", 1]["media"]["has_audio"] is False
                assert cooked["video-b1", 1]["watch"]["extraction"] == "youtube_atom"

            finished = datetime.fromisoformat(initial["finished_at"])
            time.sleep(max(0, (finished - datetime.now(timezone.utc)).total_seconds()))
            (bodies / "feed-a").write_text(atom("a", "video-a1", "video-a2", title="New feed title"))
            (bodies / "feed-b").write_text(atom("b"))
            (bodies / "channels").rename(bodies / "channels-offline")
            tape(a_failure=True)
            with service(command, sock):
                request(sock, standing + "/actions", {"action": "run_now", "idempotency_key": "enrich-pending"}, 202)
                recovered = latest(standing)
                assert recovered["feed"]["written"] == 1, recovered
                assert recovered["sites"]["channel-b"]["youtube_enriched_backlog"] == 1
                assert all("youtube_channel_batches" not in site for site in recovered["sites"].values()), recovered
                cooked = rows_at(root / "out")
                assert set(cooked) == {("video-a1", 1), ("video-a2", 1), ("video-b1", 1), ("video-b1", 2)}
                promoted = cooked["video-b1", 2]
                assert promoted["author"]["location_text"] == "PH" and "followers" not in promoted["author"]
                assert "reach" not in promoted and promoted["media"]["id"] == cooked["video-b1", 1]["media"]["id"]
                assert all(credential not in json.dumps(item) and "part=" not in json.dumps(item) for item in cooked.values())

            tape()
            (bodies / "feed-b").write_text(atom("b", "video-b1"))
            with service(command, sock):
                mission = start("mission", "mission")
                assert latest(mission)["feed"]["written"] == 3
                private = rows_at(root / "state" / "missions")
                assert set(private) == {("video-a1", 1), ("video-a2", 1), ("video-b1", 1)}
                assert all(row["watch"]["extraction"] == "youtube_videos" for row in private.values())
                assert len(rows_at(root / "out")) == 4


def test_bluesky_jetstream(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock = root / "api.sock"
        recipes = root / "recipes"
        recipes.mkdir()
        (recipes / "stream.toml").write_text('''schema = "ghimera.watch/2"
watch_id = "blue-stream"
title = "Synthetic Jetstream shard"
record_source = "bluesky"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1.0
max_delay_seconds = 1.0
max_retries = 0
[[sites]]
site_id = "shard"
hosts = ["stream.example.test", "profile.example.test"]
terms_decision = "fixture.stream"
max_items_per_run = 1
[[sites.seeds]]
kind = "jetstream"
url = "https://stream.example.test/subscribe"
[sites.seeds.jetstream]
profile_url = "https://profile.example.test/show"
profile_terms_decision = "fixture.profile"
canonical_origin = "https://posts.example.test"
actors = ["did:plc:synthetic", "did:plc:gone", "did:plc:delayed"]
languages = ["ja"]
''')
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.stream"
sources = ["bluesky"]
hosts = ["stream.example.test"]
decision = "collect"
robots = "api_terms"
[[decision]]
id = "fixture.profile"
sources = ["bluesky"]
hosts = ["profile.example.test"]
decision = "collect"
robots = "api_terms"
''')
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        anchor = int((time.time() - 30) * 1_000_000)

        def post(key, position, actor="synthetic", *, body="First https://plain.example.test/item", lang="ja", edit=False):
            return {
                "kind": "commit", "did": f"did:plc:{actor}", "time_us": anchor + position,
                "commit": {"operation": "update" if edit else "create", "collection": "app.bsky.feed.post",
                           "rkey": key, "record": {
                               "text": body, "langs": [lang], "createdAt": "2026-12-02T10:15:00Z",
                               "reply": {"parent": {"uri": "at://did:plc:parent/app.bsky.feed.post/parent"},
                                         "root": {"uri": "at://did:plc:root/app.bsky.feed.post/root"}},
                               "facets": [{"features": [
                                   {"$type": "app.bsky.richtext.facet#link", "uri": "https://authored.example.test/note"},
                                   {"$type": "app.bsky.richtext.facet#link", "uri": "https://fixture:user@excluded.test/a"},
                               ]}],
                               "embed": {"$type": "app.bsky.embed.recordWithMedia",
                                         "record": {"record": {"uri": "at://did:plc:quoted/app.bsky.feed.post/quote"}},
                                         "media": {"external": {"uri": "https://card.example.test/article"}}}}},
            }

        def tape(*, available, include_edits):
            messages = [post("other", 1, "outsider"), post("gone", 2, "gone"),
                        post("language", 3, lang="en"), post("invalid/key", 4),
                        post("first", 4, lang="ja-JP"), post("second", 4)]
            if include_edits:
                reply = post("delayed", 6, "delayed")
                record = reply["commit"]["record"]
                target = "at://did:plc:synthetic/app.bsky.feed.post/"
                record["reply"] = {role: {"uri": target + "first"} for role in ("parent", "root")}
                record["embed"]["record"]["record"]["uri"] = target + "second"
                messages.extend([post("first", 5, body="First corrected", edit=True),
                                 reply, post("after-delay", 7)])
            (bodies / "stream").write_text('not-json\n{"kind":"commit"}\n' +
                                           "".join(json.dumps(event) + "\n" for event in messages))
            (bodies / "empty").write_text("")
            endpoint = "https://stream.example.test/subscribe"
            subscription = endpoint + "?wantedCollections=app.bsky.feed.post"
            subscription += "".join(f"&wantedDids=did:plc:{actor}" for actor in ("delayed", "gone", "synthetic"))
            rows = [(endpoint, 426, "empty"), (subscription, 101, "stream")]
            for actor, status in [("synthetic", 200), ("gone", 404), ("delayed", 200 if available else 500)]:
                (bodies / actor).write_text(json.dumps({"did": f"did:plc:{actor}", "handle": f"{actor}.example.test",
                                                      "followersCount": 12, "followsCount": 4, "postsCount": 20}))
                rows.append((f"https://profile.example.test/show?actor=did%3Aplc%3A{actor}", status, actor))
            (replay / "index.jsonl").write_text("".join(json.dumps({
                "url": url, "status": status, "body": path, "headers": {"content-type": "application/json"},
            }) + "\n" for url, status, path in rows))

        command = [
            binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(root / "state"),
            "--out", str(root / "out"), "--replay", str(replay), "--allow-sources", "bluesky",
            "--decisions", str(decisions), "--workers", "1",
        ]

        def start(mode, recipe="stream", max_requests=4):
            settings = {"id": mode, "recipe": recipe, "mode": mode}
            launch = {"run_now": True} if mode == "standing" else {}
            if mode == "mission":
                settings.update(max_requests=max_requests, max_seconds=60)
            config = request(sock, "configurations", settings, 201)
            collection = request(sock, "collections", {**launch, "configuration_id": mode,
                                 "revision": config["revision"], "idempotency_key": f"start-{mode}"}, 202)
            return "collections/" + collection["id"]

        def latest(path):
            wait_until(lambda: request(sock, path), lambda value: "active_run" not in value)
            run = max(request(sock, path + "/runs")["items"], key=lambda row: row["id"])
            return request(sock, f"{path}/runs/{run['id']}")["receipt"]

        def poll(path, label):
            request(sock, path + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
            return latest(path)

        def received(directory):
            rows = {}
            for batch in directory.rglob("*.items.jsonl.gz"):
                with gzip.open(batch, "rt", encoding="utf-8") as stream:
                    for line in stream:
                        row = json.loads(line)
                        key = row["item_id"].split("/")[-1], row["version"]
                        assert key not in rows
                        rows[key] = row
            return rows

        tape(available=False, include_edits=False)
        with service(command, sock):
            assert "jetstream" in request(sock, "capabilities")["seeds"]
            watch = start("standing")
            first = latest(watch)
            assert first["feed"]["written"] == 1, first
            assert first["sites"]["shard"]["jetstream_malformed_events"] == 3
            assert first["sites"]["shard"]["jetstream_profiles_gone"] == 1
            assert next(host for host in first["hosts"] if host["host"] == "profile.example.test")["requests"] == 2
            row = received(root / "out")["first", 1]
            assert row["item_id"] == row["thread"]["post_id"] == "at://did:plc:synthetic/app.bsky.feed.post/first"
            assert row["thread"]["parent_id"].endswith("/parent") and row["thread"]["root_id"].endswith("/root")
            assert row["thread"]["quoted_id"].endswith("/quote") and row["thread"]["post_kind"] == "reply"
            assert row["author"]["handle"] == "synthetic.example.test" and row["reach"]["value"] == 12
            assert row["language"] == "ja-JP"
            assert row["watch"]["links"] == ["https://authored.example.test/note", "https://card.example.test/article",
                                              "https://plain.example.test/item"]
            assert row["provider_record"]["commit"]["rkey"] == "first"
            assert row["url"] == "https://posts.example.test/profile/did:plc:synthetic/post/first"
            mission = latest(start("mission"))
            assert mission["feed"]["written"] == 1, mission
            assert mission["sites"]["shard"]["jetstream_malformed_events"] == 3
            assert sum(host["requests"] for host in mission["hosts"]) == 4, mission
            assert set(received(root / "state" / "missions")) == {("first", 1)}
            assert set(received(root / "out")) == {("first", 1)}
            bounded = recipes / "bounded.toml"
            bounded.write_text((recipes / "stream.toml").read_text() + "events_per_run = 2\n")
            config = request(sock, "configurations", {"id": "bounded-stream", "mode": "mission", "recipe": "bounded",
                                                       "max_requests": 6, "max_seconds": 60}, 201)
            collection = request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                        "idempotency_key": "bounded-stream"}, 202)
            result = latest(f"collections/{collection['id']}")
            assert result["feed"]["written"] == 0
            assert result["sites"]["shard"]["jetstream_events"] == 2
            assert result["sites"]["shard"]["jetstream_malformed_events"] == 2
            assert all(host["host"] != "profile.example.test" for host in result["hosts"])

        tape(available=False, include_edits=True)
        with service(command, sock):
            resumed = poll(watch, "same-time")
            assert resumed["feed"]["written"] == 1
            assert resumed["sites"]["shard"]["jetstream_malformed_events"] == 2
            assert set(received(root / "out")) == {("first", 1), ("second", 1)}
            assert poll(watch, "post-edit")["feed"]["written"] == 1
            assert received(root / "out")["first", 2]["text"] == "First corrected"
            delayed = poll(watch, "appview-unavailable")
            assert delayed["feed"]["written"] == 0, delayed
            assert delayed["refusals"][-1]["reason"] == "jetstream_incomplete", delayed

        tape(available=True, include_edits=True)
        with service(command, sock):
            assert poll(watch, "appview-recovered")["feed"]["written"] == 1
            assert poll(watch, "after-recovery")["feed"]["written"] == 1
            assert poll(watch, "replay-complete")["feed"]["written"] == 0
            standing_rows = received(root / "out")
            assert set(standing_rows) == {
                ("first", 1), ("first", 2), ("second", 1), ("delayed", 1), ("after-delay", 1),
            }
            assert standing_rows["delayed", 1]["thread"]["parent_id"] == standing_rows["first", 2]["item_id"]
            assert standing_rows["delayed", 1]["thread"]["quoted_id"] == standing_rows["second", 1]["item_id"]

        def incumbent_version(event, version):
            record = event["commit"]["record"]
            key = event["commit"]["rkey"]
            actor = event["did"].split(":")[-1]
            uri = f"{event['did']}/app.bsky.feed.post/{key}"
            payload = {
                "schema": "ghimera.external-item/1", "record_source": "bluesky",
                "item_id": f"at://{uri}", "url": f"https://posts.example.test/profile/{event['did']}/post/{key}",
                "title": "", "text": record["text"], "language": record["langs"][0],
                "published_at": record["createdAt"], "collected_via": "watchlist",
                "author": {"id": event["did"], "scope": "bluesky", "handle": f"{actor}.example.test",
                           "followers": 12, "following": 4, "posts_count": 20},
                "thread": {"post_id": f"at://{uri}", "parent_id": record["reply"]["parent"]["uri"],
                           "root_id": record["reply"]["root"]["uri"], "post_kind": "reply",
                           "quoted_id": record["embed"]["record"]["record"]["uri"]},
                "reach": {"basis": "followers", "value": 12}, "provider_record": event,
            }
            text = json.dumps(payload, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
            return f"at://{uri}", {"version": version, "digest": hashlib.sha256(text.encode()).hexdigest()}

        today = datetime.now(timezone.utc).date()
        initial_versions = dict([incumbent_version(post("first", 4, lang="ja-JP"), 7),
                                 incumbent_version(post("second", 4), 4)])
        initial_state = {"schema": "ghimera.external-collector-state/1", "day": today.isoformat(),
                         "written_today": 2, "cursor": {"time_us": anchor + 4, "_versions": initial_versions}}
        snapshot = root / "incumbent.json"
        snapshot.write_text(json.dumps(initial_state))
        recipe = recipes / "stream.toml"
        recipe.write_text(recipe.read_text() + "daily_cap = 3\n")
        adopted = root / "adopted"
        adopted_out = root / "adopted-out"

        def cli(*args, status=0):
            result = subprocess.run([binary, *map(str, args)], text=True, capture_output=True, timeout=20)
            assert result.returncode == status, (args, result.stdout, result.stderr)
            return json.loads(result.stdout)

        dry_run = cli("import-bluesky-state", "--dry-run", recipe, snapshot)
        assert dry_run["versions"] == 2 and dry_run["written_today"] == 2 and not dry_run["applied"], dry_run
        malformed = root / "bad-incumbent.json"
        broken = dict(initial_state["cursor"])
        broken["_versions"] = {**initial_versions, "at://did:plc:broken/app.bsky.feed.post/wrong": {"digest": "", "version": 1}}
        malformed.write_text(json.dumps({**initial_state, "cursor": broken}))
        assert cli("import-bluesky-state", "--state", adopted, recipe, malformed, status=1)["event"] == "error"
        assert not cli("import-bluesky-state", "--state", adopted, recipe, snapshot)["replayed"]
        assert cli("import-bluesky-state", "--state", adopted, recipe, snapshot)["replayed"]
        changed = root / "different.json"
        changed.write_text(json.dumps({**initial_state, "written_today": 1}))
        assert cli("import-bluesky-state", "--state", adopted, recipe, changed, status=1)["event"] == "error"

        def native_run(path):
            return cli("run", "--state", adopted, "--out", adopted_out, "--replay", replay,
                       "--decisions", decisions, path)

        adopted_out.mkdir()
        blocked_prefix = adopted_out / "external"
        blocked_prefix.write_text("synthetic destination outage")
        pending_run = native_run(recipe)
        assert pending_run["items_unchanged"] == 2 and pending_run["feed"]["written"] == 0, pending_run
        assert pending_run["feed"]["delivery_pending"], pending_run
        rollback = root / "rollback.json"
        rejected = cli("export-bluesky-state", "--state", adopted, "--out", rollback, recipe, snapshot, status=1)
        assert "settle the Bluesky outbox" in rejected["detail"] and not rollback.exists(), rejected
        blocked_prefix.unlink()
        adopted_run = native_run(recipe)
        assert adopted_run["feed"]["written"] == 1 and not adopted_run["hosts"], adopted_run
        assert set(received(adopted_out)) == {("first", 8)}
        capped = native_run(recipe)
        assert capped["feed"]["written"] == 0 and not capped["hosts"], capped
        assert [reason["reason"] for reason in capped["refusals"]] == ["jetstream_daily_cap"], capped
        cli("export-bluesky-state", "--state", adopted, "--out", rollback, recipe, snapshot)
        projected = json.loads(rollback.read_text())
        edited = incumbent_version(post("first", 5, body="First corrected", edit=True), 8)
        assert projected["cursor"] == {"time_us": anchor + 5, "_versions": {**initial_versions, edited[0]: edited[1]}}
        assert projected["written_today"] == 3 and projected["day"] == today.isoformat()
        assert rollback.stat().st_mode & 0o777 == 0o600
        assert cli("export-bluesky-state", "--state", adopted, "--out", rollback, recipe, snapshot, status=1)["event"] == "error"

        # The next shard starts with its own count, and a prior UTC day's spend stays on that day.
        next_recipe = recipes / "next-shard.toml"
        next_recipe.write_text(recipe.read_text().replace('"blue-stream"', '"next-stream"'))
        prior = root / "prior.json"
        prior.write_text(json.dumps({**initial_state, "day": (today - timedelta(days=1)).isoformat(), "written_today": 3}))
        cli("import-bluesky-state", "--state", adopted, next_recipe, prior)
        next_run = native_run(next_recipe)
        assert next_run["feed"]["written"] == 1 and next_run["items_unchanged"] == 2, next_run

        head, site = recipe.read_text().split("[[sites]]\n", 1)
        head = head.replace('"blue-stream"', '"blue-group"').replace("[pace]", "jetstream_shards = true\n[pace]")
        with decisions.open("a") as stream:
            stream.write('''
[[decision]]
id = "fixture.stream.secondary"
sources = ["bluesky"]
hosts = ["stream.example.test"]
decision = "collect"
robots = "api_terms"
''')

        def grouped_shard(index):
            body = site.replace('"shard"', f'"shard-{index:02d}"')
            if index in (2, 3):
                body = body.replace("/subscribe", "/missing")
            elif index >= 4:
                if index == 4:
                    body = body.replace('"fixture.stream"', '"fixture.stream.secondary"')
                body += 'body_patterns = ["RUNTIME-SHARD-FILTER-NO-MATCH"]\n'
            return "\n[[sites]]\n" + body

        grouped = recipes / "group.toml"
        grouped.write_text(head + "".join(grouped_shard(index) for index in range(31)))
        (recipes / "mission-shards.toml").write_text(head + grouped_shard(0) + grouped_shard(1))
        group_state, group_out = root / "group-state", root / "group-out"
        assert cli("import-bluesky-state", "--dry-run", grouped, snapshot, status=1)["event"] == "error"
        spent = root / "spent.json"
        spent.write_text(json.dumps({**initial_state, "written_today": 3}))
        assert cli("import-bluesky-state", "--state", group_state, "--shard", "shard-00",
                   grouped, spent)["site_id"] == "shard-00"
        assert cli("import-bluesky-state", "--state", group_state, "--shard", "shard-01",
                   grouped, snapshot)["site_id"] == "shard-01"
        shard_command = [binary, "api", "--socket", str(sock), "--specs", str(recipes),
                         "--state", str(group_state), "--out", str(group_out), "--replay", str(replay),
                         "--allow-sources", "bluesky", "--decisions", str(decisions), "--workers", "4"]
        group_out.mkdir()
        blocked = group_out / "external"
        blocked.write_text("synthetic destination outage")
        with service(shard_command, sock):
            assert request(sock, "capabilities")["jetstream_shared_preflight"]
            grouped_watch = start("standing", "group")
            grouped_run = latest(grouped_watch)
            reasons = {refusal["reason"] for refusal in grouped_run["refusals"]}
            assert {"jetstream_daily_cap", "jetstream_preflight_refused"} <= reasons, grouped_run
            assert sum(row["reason"] == "jetstream_preflight_refused" for row in grouped_run["refusals"]) == 2
            assert [batch["site_id"] for batch in grouped_run["feed"]["batches"]] == ["shard-01"], grouped_run
            assert grouped_run["sites"]["shard-30"]["jetstream_events"] > 0
            assert grouped_run["feed"]["written"] == 0 and grouped_run["feed"]["delivery_pending"], grouped_run
            stream = next(host for host in grouped_run["hosts"] if host["host"] == "stream.example.test")
            assert stream["requests"] == 32, stream  # 28 upgrades, two decisions and two refused checks

            # Overlapping selections must settle both mission observations under the shared budget.
            mission = latest(start("mission", "mission-shards", max_requests=7))
            assert mission["feed"]["written"] == 2 and not mission["feed"]["delivery_pending"], mission
            assert {batch["site_id"] for batch in mission["feed"]["batches"]} == {"shard-00", "shard-01"}
            assert sum(host["requests"] for host in mission["hosts"]) == 7, mission

        cli("export-bluesky-state", "--state", group_state, "--out", root / "quiet-shard.state",
            "--shard", "shard-00", grouped, spent)
        pending = cli("export-bluesky-state", "--state", group_state, "--out", root / "pending-shard.state",
                      "--shard", "shard-01", grouped, snapshot, status=1)
        assert "settle the Bluesky outbox" in pending["detail"], pending
        blocked.unlink()
        with service(shard_command, sock):
            drained = poll(grouped_watch, "retry-group")
            assert [batch["site_id"] for batch in drained["feed"]["batches"]] == ["shard-01"], drained
            rows = received(group_out)
            assert set(rows) == {("first", 8)} and rows["first", 8]["watch"]["site_id"] == "shard-01"

        for shard_id, original, version, offset in (
            ("shard-00", spent, 7, 4), ("shard-01", snapshot, 8, 5),
        ):
            file = root / (shard_id + ".rollback")
            cli("export-bluesky-state", "--state", group_state, "--out", file, "--shard", shard_id, grouped, original)
            exported = json.loads(file.read_text())
            assert exported["written_today"] == 3 and exported["cursor"]["time_us"] == anchor + offset, exported
            assert next(value["version"] for uri, value in exported["cursor"]["_versions"].items()
                        if uri.endswith("/first")) == version


def test_growth_can_be_turned_on_and_off_for_a_running_5ch_watch(binary, incumbent=None):
    fixtures = Path(__file__).with_name("fixtures")
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        state, sock, recipes, replay = root / "state", root / "sock", root / "recipes", root / "replay"
        recipes.mkdir()
        replay.mkdir()
        (replay / "index.jsonl").write_text("")
        ordinary = (fixtures / "fivech_v2.toml").read_text().replace("*/10 * * * *", "0 0 29 2 *")
        recipe = recipes / "fivech.toml"
        command = [binary, "api", "--state", str(state), "--out", str(root / "out"), "--socket", str(sock),
                   "--specs", str(recipes), "--decisions", str(fixtures / "decisions.toml"),
                   "--allow-sources", "forum_web", "--replay", str(replay)]
        recipe.write_text(ordinary)

        def configure(status=201):
            return request(sock, "configurations", {"id": "fivech-standing", "mode": "standing", "recipe": "fivech"}, status)

        def select(config, key):
            return request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                 "idempotency_key": key}, 202)

        with service(command, sock):
            before = configure()
            running = select(before, "before")
            recipe.write_text(ordinary + "\nfollow_growth_seconds = 10800\ngrowth_reads_per_run = 5\n")
            growing = configure()
            assert growing["spec_sha256"] != before["spec_sha256"]
            request(sock, f"collections/{running['id']}/actions", {"action": "stop", "idempotency_key": "stop-1"}, 202)
            running = select(growing, "growing")
            assert running["state"] == "active"
            # A change to what is read still needs its own handover.
            recipe.write_text(ordinary.replace("max_items_per_run = 200", "max_items_per_run = 200\nstop = ['/x$']"))
            assert configure(409)["error"] == "standing_revision_requires_backfill"
            recipe.write_text(ordinary)
            assert configure()["revision"] == before["revision"]
            request(sock, f"collections/{running['id']}/actions", {"action": "stop", "idempotency_key": "stop-2"}, 202)
            assert select(before, "back")["spec_sha256"] == before["spec_sha256"]


def test_ptt_origin_spool(binary, incumbent=None):
    fixtures = Path(__file__).with_name("fixtures")
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        state, out, sock = root / "state", root / "out", root / "sock"
        recipes = root / "recipes"
        recipes.mkdir()
        ordinary = (fixtures / "ptt_v2.toml").read_text().replace("*/10 * * * *", "0 0 29 2 *")
        (recipes / "ordinary.toml").write_text(ordinary)
        protected = ordinary.replace('watch_id = "ptt"', 'watch_id = "ptt-protected"')
        protected = protected.replace("FixtureBoard", "PrivateBoard")
        protected += 'max_posts = 25\nretain_origin_evidence = false # private review\n'
        recipe = recipes / "protected.toml"
        recipe.write_text(protected)
        upgrade = fixtures.parent.parent / "tools/upgrade_spec.py"
        revise = [sys.executable, upgrade, "--dialect", "ptt", "--retain-origin-evidence", recipe]
        revised = subprocess.check_output(revise, text=True, timeout=5)
        assert revised == protected.replace("retain_origin_evidence = false", "retain_origin_evidence = true")
        recipe.write_text(revised)
        assert subprocess.check_output(revise, text=True, timeout=5) == revised
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (bodies / "empty").write_bytes(b"")
        for name in ("ptt_index.html", "ptt_article.html"):
            (bodies / name).write_bytes((fixtures / name).read_bytes())
            (bodies / ("private_" + name)).write_bytes(
                (fixtures / name).read_bytes().replace(b"FixtureBoard", b"PrivateBoard")
            )
        responses = (
            ("/robots.txt", 404, "empty", "text/plain"),
            ("/bbs/FixtureBoard/index.html", 200, "ptt_index.html", "text/html"),
            ("/bbs/FixtureBoard/M.1798000000.A.ABC.html", 200, "ptt_article.html", "text/html"),
            ("/bbs/PrivateBoard/index.html", 200, "private_ptt_index.html", "text/html"),
            ("/bbs/PrivateBoard/M.1798000000.A.ABC.html", 200, "private_ptt_article.html", "text/html"),
        )
        (replay / "index.jsonl").write_text("".join(
            json.dumps({
                "url": "https://forum.ptt.test" + path, "status": status, "body": body,
                "headers": {"content-type": mime},
            }) + "\n" for path, status, body, mime in responses
        ))
        settings = [
            "--state", str(state), "--out", str(out), "--socket", str(sock), "--specs", str(recipes),
            "--decisions", str(fixtures / "decisions.toml"), "--allow-sources", "ptt", "--replay", str(replay),
        ]
        private_spool = ["--ptt-origin-evidence", "private-spool"]

        def preflight(*args, status=0):
            result = subprocess.run([binary, "preflight", *settings, *args], text=True, capture_output=True, timeout=15)
            assert result.returncode == status, result
            return json.loads(result.stdout)

        def configure(mode, recipe, status=201):
            budget = {"max_requests": 12, "max_seconds": 30} if mode == "mission" else {}
            return request(sock, "configurations", {
                "id": f"{mode}-{recipe}", "mode": mode, "recipe": recipe, **budget,
            }, status)

        def collect(config, destination):
            started = request(sock, "collections", {
                "configuration_id": config["id"], "revision": config["revision"], "idempotency_key": config["id"],
            }, 202)
            if config["mode"] == "mission":
                destination = state / "missions" / started["id"]
            path = f"collections/{started['id']}"
            if config["mode"] == "standing":
                request(sock, path + "/actions", {"action": "run_now", "idempotency_key": "first-run"}, 202)
            run, = wait_until(lambda: request(sock, path + "/runs")["items"], bool)
            finished = wait_until(lambda: request(sock, f"{path}/runs/{run['id']}"), lambda row: "receipt" in row)
            receipt = finished["receipt"]
            assert receipt["feed"]["written"] == 5, receipt
            return destination, [
                json.loads(line)
                for batch in receipt["feed"]["batches"]
                for entry in batch["keys"]
                for line in gzip.decompress((destination / entry["key"]).read_bytes()).splitlines()
            ]

        def check_protected(destination, rows):
            expected = (bodies / "private_ptt_article.html").read_bytes()
            keys = set()
            for row in rows:
                provider = row["provider_record"]
                evidence = provider.pop("ptt_origin")
                assert evidence and evidence[0]["source_url"].startswith("https://forum.ptt.test/")
                raw = provider["raw"]
                assert raw["sha256"] == hashlib.sha256(expected).hexdigest()
                assert gzip.decompress((destination / raw["key"]).read_bytes()) == expected
                keys.add(raw["key"])
                assert "203.0.113.7" not in json.dumps(row)
                assert "198.51.100.4" not in json.dumps(row)
            assert len(keys) == 1

        result = preflight()
        assert result["standing_spool_prefix"] == "external/"
        checked = {row["recipe"]: row for row in result["recipes"]}
        assert checked["ordinary"]["standing_refusal"] is None
        assert not checked["ordinary"]["protected_destination_required"]
        assert checked["protected"]["standing_refusal"] == "recipe_requires_ptt_origin_evidence"
        assert checked["protected"]["mission_refusal"] is None
        assert checked["protected"]["protected_destination_required"]
        assert all(row["standing_refusal"] is None for row in preflight(*private_spool)["recipes"])
        assert all(row["standing_refusal"] is None and row["protected_destination_required"]
                   for row in preflight("--raw-store")["recipes"])
        assert "requires local --out" in preflight(*private_spool, "--s3-bucket", "fixture", status=1)["detail"]
        assert not any(path.exists() for path in (state, out, sock))
        out.mkdir()
        out.chmod(0o755)
        assert "mode 0700" in preflight(*private_spool, status=1)["detail"]
        out.chmod(0o700)

        command = [binary, "api", *settings]
        with service(command, sock):
            assert not request(sock, "capabilities")["standing_ptt_origin_evidence"]
            error = configure("standing", "protected", 409)
            assert error["error"] == "recipe_requires_ptt_origin_evidence", error
            check_protected(*collect(configure("mission", "protected"), out))
            assert not list(out.rglob("*.gz"))

        with service([*command, *private_spool], sock):
            assert request(sock, "capabilities")["standing_ptt_origin_evidence"]
            _, rows = collect(configure("standing", "ordinary"), out)
            assert all("ptt_origin" not in row["provider_record"] for row in rows)
            assert all("key" not in row["provider_record"].get("raw", {}) for row in rows)
            assert not list(out.rglob("*.html.gz"))
            check_protected(*collect(configure("standing", "protected"), out))
            assert len(list(out.rglob("*.html.gz"))) == 1

        saved = preflight(*private_spool, "--inspect-state", str(state))["saved_collections"]
        standing = {row["watch_id"]: row for row in saved if row["mode"] == "standing"}
        assert not standing["ptt"]["protected_destination_required"]
        assert standing["ptt-protected"]["protected_destination_required"]


def test_gateway_status(binary, incumbent=None):
    calls = []

    class Status(BaseHTTPRequestHandler):
        def do_GET(self):
            calls.append((self.path, self.headers.get("Authorization"), self.headers.get("Cookie")))
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(b'{"version":"v3.5.2","msg":"FlareSolverr is ready!","private":"hidden"}')

        def log_message(self, *args):
            pass

    with tempfile.TemporaryDirectory() as folder, ThreadingHTTPServer(("127.0.0.1", 0), Status) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            settings = Path(folder) / "policy.toml"
            example = Path(__file__).resolve().parents[2] / "examples/challenges.toml"
            settings.write_text(example.read_text().replace(":8191/", f":{server.server_port}/"))
            command = [binary, "gateway-status", str(settings)]
            for origin, code in (("https://other.example", 1), ("https://publisher.example", 0)):
                result = subprocess.run([*command, origin], text=True, capture_output=True, timeout=8)
                assert result.returncode == code, result
                assert "hidden" not in result.stdout + result.stderr
                if not code:
                    status = json.loads(result.stdout)
                    assert status["status"] == "ready"
                    assert status["automatic_recovery"] is False
                    assert status["recovery_runtime"] == "python_collector"
            assert calls == [("/", None, None)]
        finally:
            server.shutdown()
            thread.join()


def test_deployment_preflight(binary, incumbent=None):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        recipes = root / "recipes"
        recipes.mkdir()
        digest = "a" * 64
        ordinary = '''schema = "ghimera.watch/2"
watch_id = "preflight"
title = "Private fixture"
record_source = "official_media"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "fixture"
hosts = ["private.example.test"]
seeds = [{url = "https://private.example.test/private-path", kind = "item"}]
'''
        routes = {
            "ordinary": ordinary,
            "rendered": ordinary + "render_html = true\n",
            "document": ordinary + f'document_config_sha256 = "{digest}"\n',
            "mission-media": ordinary + "[sites.media]\ncapture = true\n",
            "other": ordinary.replace('"official_media"', '"web_news"'),
            "unapproved": ordinary.replace("private.example.test", "undecided.example.test"),
            "invalid": "invalid TOML fixture\n",
        }
        for name, recipe in routes.items():
            (recipes / f"{name}.toml").write_text(recipe)
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "test.preflight"
sources = ["official_media"]
hosts = ["private.example.test"]
decision = "collect"
robots = "obey"
''')
        worker = root / "worker.py"
        worker.write_text(f'''import json
import sys

for line in sys.stdin:
    request = json.loads(line)
    assert request["op"] == "hello"
    print(json.dumps({{"schema": "ghimera.worker/1", "id": request["id"], "ok": True,
                      "ops": ["render", "read_document"],
                      "document_policy_digests": ["{digest}"]}}), flush=True)
''')
        state, out, sock = root / "state", root / "out", root / "control.sock"
        options = ["--state", str(state), "--out", str(out), "--socket", str(sock),
                   "--allow-sources", "official_media", "--decisions", str(decisions)]
        worker_args = ["--worker", f"{sys.executable} {worker}"]

        def preflight(*args, status, inspect=False):
            result = subprocess.run([binary, "preflight", *options, *map(str, args)],
                                    text=True, capture_output=True, timeout=15)
            assert result.returncode == status, result
            assert all(text not in result.stdout for text in ("https://", "private-path", temporary)), result.stdout
            if not inspect:
                assert not any(path.exists() for path in (state, out, sock))
            report = json.loads(result.stdout)
            assert report["schema"] == "ghimera.collection-preflight/1"
            assert report["ok"] == (status == 0)
            if inspect:
                return report
            return {row["recipe"]: row for row in report["recipes"]}

        native = preflight("--native-only", "--detect-languages", recipes / "ordinary.toml", status=0, inspect=True)
        assert native["native_operations"] == ["detect_language"] and native["worker"] == "unconfigured"
        refused = subprocess.run([binary, "preflight", *options, "--native-only", *worker_args,
                                  str(recipes / "ordinary.toml")], capture_output=True, text=True, timeout=10)
        assert refused.returncode and "--native-only excludes" in json.loads(refused.stdout)["detail"], refused
        checked = preflight("--specs", recipes, status=1)
        assert checked["ordinary"]["ok"] and checked["ordinary"]["seed_refusals"] == []
        assert checked["rendered"]["standing_refusal"] == "recipe_requires_browser_worker"
        assert checked["document"]["mission_refusal"] == "recipe_requires_document_worker"
        assert checked["invalid"]["reason"] == "invalid_recipe"
        assert checked["other"]["mission_refusal"] == "source_not_allowed"
        assert checked["unapproved"]["seed_refusals"] == [
            {"site_id": "fixture", "seed": 1, "target": "seed", "reason": "terms_undecided"},
        ]
        assert not checked["unapproved"]["ok"]
        media = preflight("--mission-media-admissions", recipes / "mission-media.toml", status=0)["mission-media"]
        assert media["standing_refusal"] == "recipe_requires_media_admissions" and media["mission_refusal"] is None
        unavailable = preflight("--worker", root / "missing-worker", recipes / "ordinary.toml", status=1)
        assert unavailable["ordinary"]["ok"]
        selected = preflight(*worker_args, recipes / "rendered.toml", recipes / "document.toml", status=0)
        assert all(row["standing_refusal"] is None and row["mission_refusal"] is None for row in selected.values())

        mismatch = recipes / "mismatch.toml"
        mismatch.write_text(routes["document"].replace(digest, "b" * 64))
        checked = preflight(*worker_args, mismatch, status=1)
        assert checked["mismatch"]["mission_refusal"] == "document_policy_unavailable"
        missing = preflight("--inspect-state", state, status=1, inspect=True)
        assert missing["state_refusal"] == "saved_state_unavailable" and not state.exists()
        with service([incumbent or binary, "api", *options, "--specs", str(recipes), *worker_args], sock):
            for recipe, expected in selected.items():
                configuration = request(sock, "configurations", {"id": recipe, "mode": "standing", "recipe": recipe}, 201)
                assert configuration["spec_sha256"] == expected["spec_sha256"]
            refused = request(sock, "configurations", {"id": "mismatch", "mode": "standing", "recipe": "mismatch"}, 409)
            assert refused["error"] == checked["mismatch"]["mission_refusal"]
            assert not request(sock, "collections")["items"]
            standing, = (row for row in request(sock, "configurations")["items"] if row["id"] == "rendered")
            watch = request(sock, "collections", {"configuration_id": "rendered", "revision": standing["revision"],
                                                   "idempotency_key": "preflight-standing"}, 202)
            mission = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "document",
                                                       "max_requests": 5, "max_seconds": 60}, 201)
            waiting = request(sock, "collections", {"configuration_id": "mission", "revision": mission["revision"],
                                                     "idempotency_key": "preflight-mission",
                                                     "defer_initial_run": True, "await_rounds": True}, 202)
            request(sock, f"collections/{watch['id']}/actions", {"action": "pause", "idempotency_key": "pause"}, 202)
            (recipes / "rendered.toml").write_text(ordinary)
            (recipes / "document.toml").write_text(ordinary)
            report = preflight("--inspect-state", state, recipes / "rendered.toml", recipes / "document.toml",
                               status=1, inspect=True)
            assert all(row["ok"] for row in report["recipes"]), report
            saved = {row["collection_id"]: row for row in report["saved_collections"]}
            assert set(saved) == {watch["id"], waiting["id"]}
            assert saved[watch["id"]]["reason"] == "recipe_requires_browser_worker"
            assert saved[watch["id"]]["state"] == "paused"
            assert saved[waiting["id"]]["reason"] == "recipe_requires_document_worker"
            assert saved[waiting["id"]]["spec_sha256"] == mission["spec_sha256"]
            assert not any(request(sock, f"collections/{id}/runs")["items"] for id in saved)
            request(sock, f"collections/{waiting['id']}/actions", {
                "action": "cancel", "idempotency_key": "cancel-preflight",
            }, 202)
        db = state / "watch-state.sqlite3"
        original = hashlib.sha256(db.read_bytes()).hexdigest()
        report = preflight(*worker_args, "--inspect-state", state, status=0, inspect=True)
        only, = report["saved_collections"]
        assert only["revision"] == standing["revision"] and only["ok"]
        assert hashlib.sha256(db.read_bytes()).hexdigest() == original

        api = [binary, "api", *options, "--specs", str(recipes)]
        mission_revision = f"configurations/mission/revisions/{mission['revision']}"
        standing_revision = f"configurations/rendered/revisions/{standing['revision']}"
        with service([*api, *worker_args], sock):
            baseline = request(sock, "collections")
            assert request(sock, "capabilities")["configuration_preflight"] is True
            assert request(sock, mission_revision + "/preflight") == mission
            assert request(sock, standing_revision + "/preflight") == standing
            assert request(sock, "collections") == baseline

        with service(api, sock):
            assert request(sock, mission_revision) == mission
            assert request(sock, mission_revision + "/preflight", status=409) == {
                "error": "recipe_requires_document_worker",
            }
            assert request(sock, standing_revision + "/preflight", status=409) == {
                "error": "recipe_requires_browser_worker",
            }
            assert request(sock, "collections") == baseline

        other_sources = api.copy()
        other_sources[other_sources.index("--allow-sources") + 1] = "web_news"
        with service([*other_sources, *worker_args], sock):
            assert request(sock, mission_revision) == mission
            assert request(sock, mission_revision + "/preflight", status=403) == {"error": "source_not_allowed"}
            assert request(sock, "collections") == baseline
        assert hashlib.sha256(db.read_bytes()).hexdigest() == original


def test_first_alert_syndication_links(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        host = "alerts.example.test"
        feed_url = f"https://{host}/stream/feed"
        bulletin = f"https://{host}/bulletin"
        for provider in ("gdacs", "jma", "jtwc"):
            case = root / provider
            recipes, replay, state, out = (case / name for name in ("recipes", "replay", "state", "out"))
            recipes.mkdir(parents=True)
            bodies = replay / "bodies"
            bodies.mkdir(parents=True)
            sock = case / "api.sock"
            recipe = recipes / "watch.toml"
            recipe.write_text(f'''schema = "ghimera.watch/2"
watch_id = "{provider}"
title = "Synthetic hazard bulletin"
record_source = "first_alert"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "{provider}"
hosts = ["{host}"]
seeds = [{{kind = "first_alert", url = "{feed_url}"}}]
[sites.first_alert]
provider = "{provider}"
''')
            decisions = case / "decisions.toml"
            decisions.write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.hazards"
sources = ["first_alert"]
hosts = ["{host}"]
decision = "collect"
robots = "obey"
''')
            (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
            (replay / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in (
                {"url": f"https://{host}/robots.txt", "status": 200, "body": "robots",
                 "headers": {"content-type": "text/plain"}},
                {"url": feed_url, "status": 200, "body": "feed", "headers": {"content-type": "application/xml"}},
            )))

            def publish(base):
                markup = '''<p>See the <a href="notice.html?rev=1#m1">advisory</a>.
<a href="https://reports.example.test/data#table">Data</a>
<a href="mailto:info@example.test">Contact</a>
<a href="https://fixture:secret@excluded.test/path">Example credentials</a></p>'''
                if provider == "gdacs":
                    portal = f'''<rss xml:base="{base}"><channel><item><guid>fixture</guid>
<title>Test bulletin</title><link>{bulletin}</link><pubDate>Thu, 03 Dec 2026 09:00:00 GMT</pubDate>
<description><![CDATA[{markup}]]></description></item></channel></rss>'''
                else:
                    summary = (f'<summary type="xhtml"><div xmlns="http://www.w3.org/1999/xhtml">{markup}</div></summary>'
                               if provider == "jma" else f'<summary type="html"><![CDATA[{markup}]]></summary>')
                    portal = f'''<feed xmlns="http://www.w3.org/2005/Atom" xml:base="{base}"><entry><id>fixture</id>
<title>Test bulletin</title><link href="{bulletin}"/><updated>2026-12-03T09:00:00Z</updated>
{summary}</entry></feed>'''
                (bodies / "feed").write_text(portal)

            def entries(folder):
                return sorted((json.loads(line) for batch in folder.rglob("*.items.jsonl.gz")
                               for line in gzip.decompress(batch.read_bytes()).splitlines()),
                              key=lambda row: row["version"])

            def receipt(route, run_id):
                return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                  lambda row: "receipt" in row)["receipt"]

            command = [binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(state),
                       "--out", str(out), "--replay", str(replay), "--decisions", str(decisions),
                       "--allow-sources", "first_alert"]
            publish("/advisories/a/")
            with service(command, sock):
                config = request(sock, "configurations",
                                 {"id": "standing", "mode": "standing", "recipe": "watch"}, 201)
                standing = request(sock, "collections", {"configuration_id": "standing", "revision": config["revision"],
                                   "idempotency_key": "start", "run_now": True}, 202)
                route = f"collections/{standing['id']}"
                assert receipt(route, standing["active_run"])["feed"]["written"] == 1
            first, = entries(out)
            first_links = {f"https://{host}/advisories/a/notice.html?rev=1#m1", "https://reports.example.test/data#table"}
            assert set(first["watch"]["links"]) == first_links

            publish("/advisories/b/")
            with service(command, sock):
                for label, expected in (("link-correction", 1), ("repeat", 0)):
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
                    assert receipt(route, run["id"])["feed"]["written"] == expected
                config = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "watch",
                                 "max_requests": 8, "max_seconds": 60}, 201)
                mission = request(sock, "collections", {"configuration_id": "mission", "revision": config["revision"],
                                  "idempotency_key": "private"}, 202)
                assert receipt(f"collections/{mission['id']}", mission["active_run"])["feed"]["written"] == 1
            first, corrected = entries(out)
            private, = entries(state / "missions" / mission["id"])
            corrected_links = {f"https://{host}/advisories/b/notice.html?rev=1#m1", "https://reports.example.test/data#table"}
            assert set(corrected["watch"]["links"]) == set(private["watch"]["links"]) == corrected_links
            assert first["item_id"] == corrected["item_id"] == private["item_id"]
            assert first["url"] == corrected["url"] == private["url"] == bulletin
            assert first["text"] == corrected["text"] == private["text"]
            assert (first["version"], corrected["version"], private["version"]) == (1, 2, 1)
            digest = first["watch"]["content_sha256"]
            assert corrected["watch"]["content_sha256"] == digest

            adopted, adopted_out = case / "adopted", case / "adopted-out"
            previous, restored = case / "incumbent.json", case / "rollback.json"
            previous.write_text(json.dumps({
                "schema": "ghimera.external-collector-state/1", "day": datetime.now(timezone.utc).date().isoformat(),
                "written_today": 1, "cursor": {"position": {}, "versions": {
                    first["item_id"]: {"version": 7, "digest": digest},
                }},
            }))
            subprocess.run([binary, "import-first-alert-state", "--state", str(adopted), str(recipe), str(previous)],
                           check=True, capture_output=True, timeout=20)
            for expected in (1, 0):
                run = subprocess.run([binary, "run", "--state", str(adopted), "--out", str(adopted_out),
                                     "--replay", str(replay), "--decisions", str(decisions), str(recipe)],
                                     check=True, capture_output=True, timeout=20)
                assert json.loads(run.stdout)["feed"]["written"] == expected
            imported, = entries(adopted_out)
            assert imported["item_id"] == first["item_id"] and imported["version"] == 8
            assert set(imported["watch"]["links"]) == corrected_links
            subprocess.run([binary, "export-first-alert-state", "--state", str(adopted), "--out", str(restored),
                            str(recipe), str(previous)], check=True, capture_output=True, timeout=20)
            snapshot = json.loads(restored.read_bytes())
            assert snapshot["cursor"]["versions"] == {first["item_id"]: {"version": 8, "digest": digest}}
            assert snapshot["written_today"] == 2


def test_preflight_provider_credentials(binary, incumbent=None):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        recipes = root / "recipes"
        recipes.mkdir()

        def recipe(name, source, hosts, route):
            path = recipes / f"{name}.toml"
            path.write_text(f'''schema = "ghimera.watch/2"
watch_id = "{name}"
title = "Credential preflight fixture"
record_source = "{source}"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "fixture"
hosts = {json.dumps(hosts)}
{route}
''')

        records = '''[[sites.seeds]]
kind = "api"
url = "https://records.test/entries"
[sites.seeds.api]
{credential}
[sites.seeds.records]
path = "items"
id = "{{id}}"
title = "{{title}}"
body = "{{body}}"
url = "https://records.test/entry/{{id}}"
published = "published"
'''
        recipe("auth-api", "calendar", ["records.test"], records.format(
            credential='credential_env = "GHN_PREFLIGHT_FIXTURE_API"\ncredential_header = "X-Api-Key"'))
        recipe("public-api", "calendar", ["records.test"], records.format(credential=""))
        recipe("outages", "first_alert", ["alerts.test"], '''seeds = [{kind="first_alert",url="https://alerts.test/outages"}]
[sites.first_alert]
provider = "cloudflare"
credential_env = "GHN_PREFLIGHT_FIXTURE_OUTAGE"''')
        recipe("video", "youtube", ["video.test", "video-api.test"], '''[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.test/feed"
[sites.seeds.youtube_atom]
channel_id = "fixture-channel"
canonical_origin = "https://video.test"
[sites.seeds.youtube_atom.comments]
threads_url = "https://video-api.test/threads"
replies_url = "https://video-api.test/replies"
[sites.seeds.youtube_atom.comments.api]
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
credential_env = "GHN_PREFLIGHT_FIXTURE_COMMENTS"
credential_header = "X-Api-Key"
quota_scope = "fixture-comments"
daily_units = 100
[sites.seeds.youtube_atom.enrichment]
videos_url = "https://video-api.test/videos"
channels_url = "https://video-api.test/channels"
[sites.seeds.youtube_atom.enrichment.api]
credential_env = "GHN_PREFLIGHT_FIXTURE_VIDEOS"
credential_header = "X-Api-Key"
quota_scope = "fixture-videos"
daily_units = 100''')
        sources = "calendar,first_alert,youtube"
        decisions = root / "decisions.toml"

        def policies(api_posture):
            decisions.write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.atom"
sources = ["youtube"]
hosts = ["video.test"]
decision = "collect"
robots = "obey"
[[decision]]
id = "fixture.records"
sources = ["calendar"]
hosts = ["records.test"]
decision = "collect"
robots = "api_terms"
[[decision]]
id = "fixture.providers"
sources = ["youtube", "first_alert"]
hosts = ["video-api.test", "alerts.test"]
decision = "collect"
robots = "{api_posture}"
''')

        cases = ("API", "OUTAGE", "COMMENTS", "VIDEOS")
        names = {kind: f"GHN_PREFLIGHT_FIXTURE_{kind}" for kind in cases}
        base_env = {name: value for name, value in os.environ.items() if name not in names.values()}
        sentinel = "SYNTHETIC-KEY-DO-NOT-REPORT"
        valid = {name: sentinel for name in names.values()}

        def preflight(status, values, *args):
            result = subprocess.run([binary, "preflight", "--allow-sources", sources, "--decisions", str(decisions),
                                     *map(str, args)], env={**base_env, **values}, capture_output=True, text=True, timeout=15)
            assert result.returncode == status, result
            assert all(value not in result.stdout + result.stderr for value in (sentinel, "https://", *names.values()))
            return json.loads(result.stdout)

        def configured(status, values):
            return {row["recipe"]: row for row in preflight(status, values, "--specs", recipes)["recipes"]}

        policies("api_terms")
        missing = configured(1, {})
        assert missing["public-api"]["ok"] and missing["public-api"]["credential_refusals"] == []
        assert missing["auth-api"]["credential_refusals"] == [
            {"site_id": "fixture", "seed": 1, "target": "seed", "reason": "api_credential_unavailable"},
        ]
        assert missing["outages"]["credential_refusals"] == missing["auth-api"]["credential_refusals"]
        assert [row["target"] for row in missing["video"]["credential_refusals"]] == ["comments", "enrichment"]
        invalid = {**valid, names["API"]: "", names["OUTAGE"]: sentinel + "\r\n", names["COMMENTS"]: "x" * 8193}
        failed = configured(1, invalid)
        assert failed["auth-api"]["credential_refusals"] and failed["outages"]["credential_refusals"]
        assert [row["target"] for row in failed["video"]["credential_refusals"]] == ["comments"]
        assert all(row["ok"] for row in configured(0, valid).values())

        policies("obey")
        denied = configured(1, valid)
        assert denied["outages"]["seed_refusals"] == [
            {"site_id": "fixture", "seed": 1, "target": "seed", "reason": "api_terms_required"},
        ]
        assert [row["target"] for row in denied["video"]["seed_refusals"]] == ["comment_threads", "comment_replies", "videos", "channels"]
        assert denied["video"]["credential_refusals"] == []
        policies("api_terms")

        state, sock = root / "state", root / "collector.sock"
        assert not state.exists()
        with service([incumbent or binary, "api", "--state", str(state), "--out", str(root / "out"),
                      "--specs", str(recipes), "--socket", str(sock), "--decisions", str(decisions),
                      "--allow-sources", sources], sock):
            configuration = request(sock, "configurations", {"id": "video", "mode": "mission", "recipe": "video",
                                                              "max_seconds": 60, "max_requests": 10}, 201)
            collection = request(sock, "collections", {"configuration_id": "video", "revision": configuration["revision"],
                                 "idempotency_key": "video", "await_rounds": True, "defer_initial_run": True}, 202)
            for status, environment in ((1, {}), (0, valid)):
                row, = preflight(status, environment, "--inspect-state", state)["saved_collections"]
                assert row["collection_id"] == collection["id"] and row["ok"] == (status == 0)
                assert bool(row["credential_refusals"]) == (status == 1)
            assert request(sock, f"collections/{collection['id']}/runs")["items"] == []


def test_resolve_shared_mission_site(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock = root / "api.sock"
        (root / "mission.toml").write_text(r'''schema = "ghimera.watch/2"
watch_id = "shared-fixture"
title = "Shared host fixture"
record_source = "calendar"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "alpha"
hosts = ["shared.test"]
seeds = [{url="https://shared.test/seed-a",kind="item"}]
follow = ['^https://shared\.test/alpha/']
stop = ['/retired$']
[[sites]]
site_id = "beta"
hosts = ["shared.test"]
seeds = [{url="https://shared.test/seed-b",kind="item"}]
follow = ['^https://shared\.test/alpha/shared$']
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture"
sources = ["calendar"]
hosts = ["shared.test"]
decision = "collect"
robots = "obey"
''')
        with service([binary, "api", "--socket", str(sock), "--specs", str(root),
                      "--state", str(root / "state"), "--out", str(root / "out"),
                      "--decisions", str(root / "decisions.toml"), "--allow-sources", "calendar"], sock):
            assert request(sock, "capabilities")["mission_site_resolution"] is True
            config = request(sock, "configurations", {"id": "fixture", "mode": "mission", "recipe": "mission",
                                                       "max_requests": 5, "max_seconds": 30}, 201)
            endpoint = f"configurations/fixture/revisions/{config['revision']}/resolve-mission-site"

            def resolve(path, status=200):
                return request(sock, endpoint, {"url": "https://shared.test/" + path,
                                                "site_ids": ["alpha", "beta"]}, status)

            assert resolve("seed-b") == {"state": "resolved", "site_id": "beta"}
            assert resolve("alpha/new") == {"state": "resolved", "site_id": "alpha"}
            assert resolve("alpha/shared") == {"state": "ambiguous"}
            assert resolve("unlisted") == {"state": "unmatched"}
            assert resolve("alpha/retired", 403)["error"] == "lead_out_of_scope"
            assert request(sock, "collections")["items"] == []


def test_preflight_checks_saved_mission_leads(binary, incumbent=None):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        state, sock = root / "state", root / "collector.sock"
        (root / "mission.toml").write_text('''schema = "ghimera.watch/2"
watch_id = "preflight-leads"
title = "Mission leads fixture"
record_source = "calendar"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "fixture"
hosts = ["seed.test", "lead.test"]
seeds = [{url="https://seed.test/configured",kind="item"}]
stop = ['/retired$']
''')

        def decisions(name, lead_decision):
            path = root / f"{name}.toml"
            path.write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.seed"
sources = ["calendar"]
hosts = ["seed.test"]
decision = "collect"
robots = "obey"
[[decision]]
id = "fixture.lead"
sources = ["calendar"]
hosts = ["lead.test"]
decision = "{lead_decision}"
robots = "obey"
''')
            return path

        allowed = decisions("allowed", "collect")
        refused = decisions("refused", "refuse")
        lead_url = "https://lead.test/private-lead"
        bodies = root / "bodies"
        bodies.mkdir()
        pipe = bodies / "lead"
        os.mkfifo(pipe, 0o600)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        rows = [(lead_url, "lead", "text/html"), ("https://lead.test/robots.txt", "robots", "text/plain")]
        (root / "index.jsonl").write_text("".join(json.dumps({"url": url, "status": 200, "body": body,
                                    "headers": {"content-type": mime}}) + "\n" for url, body, mime in rows))

        def preflight(policies, status):
            result = subprocess.run([binary, "preflight", "--inspect-state", str(state),
                                     "--allow-sources", "calendar", "--decisions", str(policies)],
                                    capture_output=True, text=True, timeout=10)
            assert result.returncode == status, result
            assert lead_url not in result.stdout and "private-lead" not in result.stdout
            report = json.loads(result.stdout)
            assert report["ok"] == (status == 0)
            row, = report["saved_collections"]
            assert row["seed_refusals"] == []
            return row

        def open_when_reading():
            try:
                return os.fdopen(os.open(pipe, os.O_WRONLY | os.O_NONBLOCK), "w")
            except OSError as error:
                if error.errno != errno.ENXIO:
                    raise
                return None

        command = ["api", "--state", str(state), "--out", str(root / "out"),
                   "--specs", str(root), "--socket", str(sock), "--decisions", str(allowed),
                   "--allow-sources", "calendar", "--replay", str(root)]
        with service([incumbent or binary, *command], sock):
            config = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "mission",
                                                       "max_requests": 10, "max_seconds": 45}, 201)
            collection = request(sock, "collections", {"configuration_id": "mission", "revision": config["revision"],
                                 "idempotency_key": "start", "await_rounds": True, "defer_initial_run": True}, 202)
            route = f"collections/{collection['id']}"
            if incumbent is None:
                retired = {"site_id": "fixture", "url": "https://lead.test/retired"}
                for name, capture in (
                    ("lead", {}),
                    ("capture", {"capture": {"max_bytes": 4096, "max_seconds": 20, "response_only": True}}),
                ):
                    rejected = request(sock, f"{route}/rounds", {
                        "round_id": f"retired-{name}", "leads": [retired], **capture,
                    }, 403)
                    assert rejected["error"] == "lead_out_of_scope"
                assert request(sock, route)["state"] == "awaiting_round"
                assert not request(sock, f"{route}/runs")["items"]
            accepted = request(sock, f"{route}/rounds", {"round_id": "lead", "leads": [{"site_id": "fixture", "url": lead_url}],
                               "capture": {"max_bytes": 4096, "max_seconds": 20, "response_only": True}}, 202)
            with wait_until(open_when_reading, bool) as output:
                try:
                    changed = preflight(refused, 1)
                    assert changed["active_run_id"] == accepted["id"]
                    assert changed["lead_refusals"] == [{"site_id": "fixture", "lead": 1, "reason": "terms_refused"}]
                    assert preflight(allowed, 0)["lead_refusals"] == []
                finally:
                    output.write("<article>Original lead evidence</article>")
            run = wait_until(lambda: request(sock, f"{route}/runs/{accepted['id']}"),
                             lambda row: row["state"] == "completed")
            assert run["receipt"]["original_response"]["status"] == 200
            after = preflight(refused, 0)
            assert after["state"] == "awaiting_round" and after["lead_refusals"] == []

        if incumbent is None:
            # Reopen a locally saved round in the format written before the admission check.
            queued = {**accepted, "id": "0000000000000002", "queued_at": time.time(),
                      "leads": [{"site_id": "fixture", "url": "https://lead.test/retired"}]}
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                with db:
                    db.execute("INSERT INTO native_control(kind,id,value) VALUES (?,?,?)",
                               (f"runs:{collection['id']}", queued["id"], json.dumps(queued)))
                    db.execute("UPDATE native_control SET value=json_set(value,'$.active_run',?,"
                               "'$.run_count',2,'$.deadline',?) WHERE kind='collections' AND id=?",
                               (queued["id"], time.time() + 45, collection["id"]))
            pending = preflight(allowed, 1)
            assert pending["lead_refusals"] == [{"lead": 1, "reason": "lead_out_of_scope"}]
            with service([binary, *command], sock):
                refused_run = wait_until(lambda: request(sock, f"{route}/runs/{queued['id']}"),
                                         lambda row: row["state"] == "failed")
                assert refused_run["receipt"]["error"] == "lead_out_of_scope"


def test_preflight_reports_saved_watch_request_delivery(binary, incumbent=None):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        state, out, sock = root / "state", root / "out", root / "control.sock"
        specs = root / "specs"
        specs.mkdir()
        bodies = root / "bodies"
        bodies.mkdir()
        pipe = bodies / "article"
        os.mkfifo(pipe, 0o600)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        origin = "https://fixture.test"
        (root / "index.jsonl").write_text("".join(
            json.dumps({"url": origin + route, "status": 200, "body": filename,
                        "headers": {"content-type": mimetype}}) + "\n"
            for route, filename, mimetype in (
                ("/robots.txt", "robots", "text/plain"), ("/article", "article", "text/html"),
            )
        ))
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture"
sources = ["ptt"]
hosts = ["fixture.test"]
decision = "collect"
robots = "obey"
''')
        options = ["--out", str(out), "--allow-sources", "ptt", "--decisions", str(decisions), "--raw-store"]
        request_mode = ["--watch-request-sources", "ptt"]

        def writer_when_reading():
            try:
                return os.fdopen(os.open(pipe, os.O_WRONLY | os.O_NONBLOCK), "w")
            except OSError as error:
                if error.errno != errno.ENXIO:
                    raise
                return None

        with service([incumbent or binary, "api", "--state", str(state), "--socket", str(sock),
                      "--specs", str(specs), "--replay", str(root), *options, *request_mode], sock):
            empty = [binary, "preflight", "--inspect-state", str(state), *options]
            outcome = subprocess.run([*empty, *request_mode], capture_output=True, text=True, timeout=10)
            assert outcome.returncode == 0, outcome
            report = json.loads(outcome.stdout)
            assert not report["saved_collections"]
            assert report["watch_requests"] == [
                {"record_source": "ptt", "protected_destination_required": True, "ok": True},
            ]
            outcome = subprocess.run([*empty, "--watch-request-sources", "calendar,ptt"],
                                     capture_output=True, text=True, timeout=10)
            assert outcome.returncode == 1, outcome
            report = json.loads(outcome.stdout)
            assert not report["ok"] and not report["saved_collections"]
            assert report["watch_requests"] == [
                {"record_source": "calendar", "protected_destination_required": False,
                 "ok": False, "reason": "source_not_allowed"},
                {"record_source": "ptt", "protected_destination_required": True, "ok": True},
            ]
            queued = request(sock, "watch-requests", {
                "schema": "ghimera.watch-request/1", "request_id": "saved-request", "record_source": "ptt",
                "requested_by": "fixture", "reason": "Fill an approved source gap",
                "urls": [origin + "/article"], "language": "en", "max_items": 1,
            }, 202)
            with wait_until(writer_when_reading, bool) as writer:
                try:
                    for flags, status in ((request_mode, 0), ([], 1)):
                        outcome = subprocess.run([binary, "preflight", "--inspect-state", str(state),
                                                  *options, *flags], capture_output=True, text=True, timeout=10)
                        assert outcome.returncode == status, outcome
                        report = json.loads(outcome.stdout)
                        saved, = report["saved_collections"]
                        assert saved["mode"] == "mission" and saved["watch_request"] is True
                        assert saved["watch_id"] == queued["watch_id"] and saved["spec_sha256"] == queued["spec_sha256"]
                        assert saved["protected_destination_required"] and saved["ok"] == (status == 0)
                        assert saved["reason"] == ("watch_request_source_not_allowed" if status else None)
                finally:
                    writer.write("<article><h1>Fixture article</h1><p>Original body.</p></article>")
            path = f"collections/{queued['id']}/runs/{queued['active_run']}"
            settled = wait_until(lambda: request(sock, path), lambda row: "receipt" in row)
            assert settled["receipt"]["feed"]["written"] == 1
            assert not (state / "missions").exists()


def test_offline_documents(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        digest = "1" * 64
        (root / "docs.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "document-replay"
title = "Synthetic documents"
record_source = "official_media"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "document"
hosts = ["document.test"]
document_config_sha256 = "{digest}"
seeds = [
    {{url = "https://document.test/slow.pdf", kind = "item"}},
    {{url = "https://document.test/rejected.pdf", kind = "item"}},
    {{url = "https://document.test/official.pdf", kind = "item"}},
]
''')
        (root / "unloaded.toml").write_text((root / "docs.toml").read_text().replace(digest, "2" * 64))
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "test.document"
sources = ["official_media"]
hosts = ["document.test"]
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        pdf = b"%PDF-1.4\nsynthetic body\n"
        (bodies / "pdf").write_bytes(pdf)
        entries = [("robots.txt", "robots", "text/plain"),
                   ("slow.pdf", "pdf", "application/pdf"),
                   ("official.pdf", "pdf", "application/pdf"),
                   ("rejected.pdf", "pdf", "application/pdf")]
        (root / "index.jsonl").write_text("\n".join(
            json.dumps({"url": "https://document.test/" + path, "body": name, "status": 200,
                        "headers": {"content-type": mime}}) for path, name, mime in entries))
        worker = root / "reader.py"
        worker.write_text('''import base64
import hashlib
import json
import os
from pathlib import Path
import sys
import time

for line in sys.stdin:
    request = json.loads(line)
    answer = dict(schema="ghimera.worker/1", id=request["id"], ok=True)
    if request["op"] == "hello":
        answer["ops"] = ["read_document"]
        answer["document_timeout_seconds"] = 1.0
        answer["document_policy_digests"] = ["2" * 64 if Path(__file__).with_name("alternate").exists() else "1" * 64]
    else:
        assert request["op"] == "read_document" and request["config_digest"] == "1" * 64
        if request["final_url"].endswith("/slow.pdf"):
            try:
                time.sleep(30)
            except KeyboardInterrupt:
                with Path(__file__).with_name("interrupted").open("a") as marker:
                    marker.write(f"{os.getpid()}\\n")
                sys.exit(130)
        digest = hashlib.sha256(base64.b64decode(request["body_b64"])).hexdigest()
        assert request["source_sha256"] == digest and request["status"] == 200
        text = "Recovered document text. It cites https://citation.test/appendix."
        answer.update(title="Original notice", text=text, language="en",
                      links=["https://citation.test/attachment", "file:///unwanted"],
                      document_parse=dict(schema="chimera.document-parse/2", source_sha256=digest,
                          source_url=request["final_url"], text_sha256=hashlib.sha256(text.encode()).hexdigest(),
                          config_digest=request["config_digest"], pipeline="standard"))
        if request["final_url"].endswith("/rejected.pdf"):
            answer["document_parse"]["source_sha256"] = "0" * 64
    print(json.dumps(answer), flush=True)
''')
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "official_media"]
        with service(command, sock):
            error = request(sock, "configurations", {"id": "disabled", "mode": "standing", "recipe": "docs"}, 409)
            assert error["error"] == "recipe_requires_document_worker"
        with service(command + ["--worker", f"{sys.executable} {worker}"], sock):
            assert request(sock, "capabilities")["read_document"]
            assert request(sock, "capabilities")["document_policy_digests"] == [digest]
            for mode, budgets, opts in (
                ("standing", {}, {"run_now": True}), ("mission", {"max_requests": 4, "max_seconds": 30}, {}),
            ):
                bad = request(sock, "configurations", {"id": "unloaded", "mode": mode, "recipe": "unloaded", **budgets}, 409)
                assert bad["error"] == "document_policy_unavailable"
                cfg = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "docs", **budgets}, 201)
                collection = request(sock, "collections", {"configuration_id": mode, "revision": cfg["revision"],
                                                           "idempotency_key": mode, **opts}, 202)
                route = f"collections/{collection['id']}"
                wait_until(lambda: request(sock, route), lambda row: "active_run" not in row)
                run, = request(sock, route + "/runs")["items"]
                receipt = request(sock, route + "/runs/" + run["id"])["receipt"]
                assert receipt["feed"]["written"] == 1, receipt
                assert sum(host["requests"] for host in receipt["hosts"]) <= 4, receipt
                calls = receipt["worker_calls"]["read_document"]
                assert calls["answered"] == 2 and calls["failed"] == 1, receipt
                assert any(item["url"].endswith("/slow.pdf") and "deadline exceeded" in item["detail"]
                           for item in receipt["refusals"]), receipt
                destination = root / "out" if mode == "standing" else root / "state" / "missions" / collection["id"]
                batch, = destination.rglob("*.items.jsonl.gz")
                row = json.loads(gzip.decompress(batch.read_bytes()))
                assert row["url"] == "https://document.test/official.pdf"
                assert row["watch"]["extraction"] == "document_worker"
                assert row["watch"]["links"] == ["https://citation.test/attachment", "https://citation.test/appendix"]
                evidence = row["provider_record"]["document_parse"]
                assert evidence["source_sha256"] == row["watch"]["body_sha256"] == hashlib.sha256(pdf).hexdigest()
                assert evidence["config_digest"] == digest
            interrupted = (root / "interrupted").read_text().splitlines()
            assert len(set(interrupted)) == len(interrupted) == 2
            assert all(not Path(f"/proc/{pid}").exists() for pid in interrupted)

            # The next slow read restarts the worker with a different private binding.
            (root / "alternate").touch()
            mission = request(sock, "collections", {"configuration_id": "mission", "revision": cfg["revision"],
                                                    "idempotency_key": "changed-worker"}, 202)
            route = f"collections/{mission['id']}"
            run = wait_until(lambda: request(sock, route + "/runs/" + mission["active_run"]),
                             lambda row: "receipt" in row)
            receipt = run["receipt"]
            assert receipt["feed"]["written"] == 0, receipt
            assert sum("document policy unavailable" in row["detail"] for row in receipt["refusals"]) == 2, receipt

        with service(command + ["--worker", f"{sys.executable} {worker}"], sock):
            assert request(sock, "capabilities")["document_policy_digests"] == ["2" * 64]
            error = request(sock, "collections", {"configuration_id": "mission", "revision": cfg["revision"],
                                                  "idempotency_key": "restart-without-original-policy"}, 409)
            assert error["error"] == "document_policy_unavailable"


def test_publisher_articles(binary, seed_kind="feed", pdf=False, document=False, rotate_document=False, import_html=False):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        pin = "a" * 64
        next_pin = "c" * 64
        source = "web_news" if rotate_document else "official_media"
        document_pin = f'\ndocument_config_sha256 = "{pin}"' if document else ""
        profile = "" if pdf else '[publisher_extraction_profiles.release]\nbody = ["article"]\n'
        choose_profile = "" if pdf else 'publisher_extraction_profile = "release"'
        release_url = "https://publisher.test/release"
        title = "Official release"
        pdf_text = "Publisher text cites https://documentation.test/appendix?part=2#references。"
        article_day = "2026-12-03"
        (root / "publisher.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "publisher"
title = "Synthetic release feed"
record_source = "{source}"
schedule = "0 0 29 2 *"
publisher_articles = true
[publisher_limits]
max_discovery_requests = 2
max_articles = 2
{profile}
[[sites]]
site_id = "publisher"
hosts = ["publisher.test"]
seeds = [{{url = "https://publisher.test/discovery", kind = "{seed_kind}"}}]
follow = ["^https://publisher[.]test/release$"]
{choose_profile}
{document_pin}
''')
        (root / "decisions.toml").write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "test.publisher"
sources = ["{source}"]
hosts = ["publisher.test"]
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        article_opening = 'A synthetic official release names the source material. ' * 5
        article = ('<html lang="en"><head><meta charset="utf-8"><title>Official release</title></head><article><p>' +
                   article_opening +
                   '<a href="https://documentation.test/statement">source statement</a> '
                   '追記は https://documentation.test/appendix?part=2#references。 '
                   '</p></article></html>')
        entries = [
            ("robots.txt", "text/plain", "User-agent: *\nAllow: /\n"),
            ("release", "application/pdf", "%PDF-1.4\n") if pdf else ("release", "text/html", article),
        ]
        if seed_kind == "sitemap":
            entries.extend([
                ("discovery", "application/xml", '<sitemapindex><sitemap><loc>/child.xml</loc></sitemap>'
                 '<sitemap><loc>https://unscoped.test/map</loc></sitemap></sitemapindex>'),
                ("child.xml", "application/xml", '<urlset><url><loc>/release</loc>'
                 '<published>2026-12-03</published></url></urlset>'),
            ])
        else:
            entries.append(("discovery", "application/rss+xml", '<rss xml:base="/series/"><channel>'
                            '<item><title>Official release</title>'
                            '<link xml:base="../">release</link><pubDate>2026-12-03</pubDate></item>'
                            '<item><link>https://unscoped.test/story</link></item></channel></rss>'))
        index = []
        for path, media, body in entries:
            (bodies / path).write_text(body)
            index.append({"url": f"https://publisher.test/{path}", "body": path,
                          "status": 200, "headers": {"content-type": media}})
        (root / "index.jsonl").write_text("\n".join(json.dumps(row) for row in index))
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", source]
        if rotate_document:
            command.append("--reload-decisions")
        without_worker = command.copy()
        if pdf:
            worker = root / "worker.py"
            worker.write_text('''import hashlib
import json
import sys

for line in sys.stdin:
    request = json.loads(line)
    answer = {"schema": "ghimera.worker/1", "id": request["id"], "ok": True}
    if request["op"] == "hello":
        answer["ops"] = ["publisher_pdf"]
        if sys.argv[1] == "offline":
            answer["ops"].append("read_document")
            if len(sys.argv) > 2:
                answer["document_policy_digests"] = ["a" * 64, "c" * 64]
    else:
        answer.update(
            title="Official release",
            text="Publisher text cites https://documentation.test/appendix?part=2#references。",
            links=["https://documentation.test/statement", "file:///unsafe",
                   "https://user:secret@documentation.test/refused", "https://documentation.test/statement"],
        )
        if request["op"] == "read_document":
            assert request["config_digest"] in ("a" * 64, "c" * 64)
            answer["language"] = "en"
            answer["document_parse"] = dict(
                schema="chimera.document-parse/1", pipeline="native", source_url=request["final_url"],
                source_sha256=request["source_sha256"], config_digest=request["config_digest"],
                text_sha256=hashlib.sha256(answer["text"].encode()).hexdigest(), layout_sha256="b" * 64,
            )
        else:
            assert request["op"] == "publisher_pdf"
    print(json.dumps(answer), flush=True)
''', encoding="utf-8")
            worker_mode = "offline" if document else "legacy"
            advertises_policies = " advertised" if rotate_document else ""
            command.extend(["--worker", f"{sys.executable} {worker} {worker_mode}{advertises_policies}"])

        if document or import_html:
            old_text = pdf_text if document else (
                article_opening + "source statement "
                "追記は https://documentation.test/appendix?part=2#references。"
            )
            legacy_digest = hashlib.sha256(json.dumps(
                [release_url, title, old_text, "en", article_day, ""], ensure_ascii=False,
            ).encode()).hexdigest()
            snapshot = root / "writer.snapshot.json"
            snapshot.write_text(json.dumps({
                "schema": "ghimera.external-collector-state/1", "day": datetime.now(timezone.utc).date().isoformat(),
                "written_today": 1, "cursor": {"seen": {release_url: {
                    "version": 5, "digest": legacy_digest, "etag": '"prior-version"', "last_modified": "",
                }}},
            }))
            imported = subprocess.run(
                [binary, "import-publisher-state", "--state", str(root / "state"), str(snapshot),
                 str(root / "publisher.toml")], check=True, capture_output=True, text=True,
            )
            assert json.loads(imported.stdout)["versions"] == 1

        with service(command, sock):
            features = request(sock, "capabilities")
            assert features["publisher_articles"] and features["publisher_run_limits"]
            assert features["publisher_extraction_profiles"]
            assert features["publisher_pdf"] == pdf
            assert features["read_document"] == document
            for mode, limits, opts in (
                ("standing", {}, {"run_now": True}), ("mission", {"max_requests": 4, "max_seconds": 30}, {}),
            ):
                configuration = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "publisher", **limits}, 201)
                collection = request(sock, "collections", {"configuration_id": mode, "revision": configuration["revision"],
                                                           "idempotency_key": mode, **opts}, 202)
                route = f"collections/{collection['id']}"
                if mode == "standing":
                    standing_route, standing_revision = route, configuration["revision"]
                wait_until(lambda: request(sock, route), lambda row: "active_run" not in row)
                run, = request(sock, route + "/runs")["items"]
                receipt = request(sock, route + f"/runs/{run['id']}")["receipt"]
                assert receipt["feed"]["written"] == 1, receipt
                assert receipt["publisher_budget"]["article_requests"] == 1, receipt
                assert all(host["host"] == "publisher.test" for host in receipt["hosts"]), receipt
                destination = root / "out" if mode == "standing" else root / "state" / "missions" / collection["id"]
                output, = destination.rglob("*.items.jsonl.gz")
                row = json.loads(gzip.decompress(output.read_bytes()))
                assert row["title"] == title and row["item_id"] == release_url
                assert row["published_at"] == article_day
                assert row["watch"]["links"] == [
                    "https://documentation.test/statement",
                    "https://documentation.test/appendix?part=2#references",
                ]
                assert row["version"] == (6 if mode == "standing" and (document or import_html) else 1)
                if document:
                    evidence = row["provider_record"]["document_parse"]
                    assert evidence["source_sha256"] == hashlib.sha256((bodies / "release").read_bytes()).hexdigest()
                    assert evidence["config_digest"] == pin
                if (document or import_html) and mode == "standing":
                    discovery = bodies / "discovery"
                    with discovery.open("a") as feed:
                        feed.write("\n<!-- Keep the article and its date in a refreshed feed. -->\n")
                    retry = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "unchanged"}, 202)
                    repeated_run = wait_until(lambda: request(sock, route + "/runs/" + retry["id"]),
                                              lambda row: "receipt" in row)
                    repeated = repeated_run["receipt"]
                    if document:
                        assert repeated["worker_calls"]["read_document"]["answered"] == 1, repeated
                    assert repeated["items_unchanged"] == 1 and repeated["feed"]["written"] == 0, repeated

        if document or import_html:
            rollback = root / "writer.rollback.json"
            subprocess.run(
                [binary, "export-publisher-state", "--state", str(root / "state"), "--out", str(rollback),
                 str(snapshot), str(root / "publisher.toml")], check=True, capture_output=True, text=True,
            )
            exported = json.loads(rollback.read_bytes())
            restored = exported["cursor"]["seen"][release_url]
            assert restored["version"] == 6 and restored["digest"] == legacy_digest
            assert exported["written_today"] == 2

        if rotate_document:
            recipe = (root / "publisher.toml").read_text()
            (root / "rotation.toml").write_text(recipe.replace(pin, next_pin))
            (root / "not-loaded.toml").write_text(recipe.replace(pin, "d" * 64))
            (root / "generated.toml").write_text(recipe.replace(document_pin, ""))
            endpoint = standing_route + "/publisher-refresh"
            refresh = {"recipe": "rotation", "expected_revision": standing_revision, "idempotency_key": "rotate"}
            with service(without_worker, sock):
                assert request(sock, endpoint, refresh, 409)["error"] == "recipe_requires_document_worker"
                assert request(sock, standing_route)["revision"] == standing_revision
            with service(command, sock):
                wrong = {**refresh, "recipe": "not-loaded", "idempotency_key": "not-loaded"}
                assert request(sock, endpoint, wrong, 409)["error"] == "document_policy_unavailable"
                assert request(sock, standing_route)["revision"] == standing_revision
                revised = request(sock, endpoint, refresh, 202)
                assert revised["revision"] != standing_revision and "pending_revision" not in revised
                retained = request(sock, endpoint, {"recipe": "generated", "expected_revision": revised["revision"],
                                                   "idempotency_key": "refresh-outlets"}, 202)
                assert retained["revision"] == revised["revision"]
                run = request(sock, standing_route + "/actions", {"action": "run_now", "idempotency_key": "after-rotation"}, 202)
                rotated = wait_until(lambda: request(sock, standing_route + "/runs/" + run["id"]),
                                     lambda row: "receipt" in row)
                assert rotated["receipt"]["feed"]["written"] == 1, rotated
                assert rotated["receipt"]["worker_calls"]["read_document"]["answered"] == 1, rotated
                delivered = [json.loads(gzip.decompress(batch.read_bytes())) for batch in (root / "out").rglob("*.items.jsonl.gz")]
                new, = (row for row in delivered if row["version"] == 7)
                assert new["item_id"] == release_url and new["text"] == pdf_text
                assert new["provider_record"]["document_parse"]["config_digest"] == next_pin




def test_watch_pdf_text_restores_the_incumbent_date_fallback(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        specs, replay, out = (root / entry for entry in ("specs", "replay", "out"))
        specs.mkdir()
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (specs / "pdf-reports.toml").write_text("""schema = "ghimera.watch/1"
watch_id = "pdf-reports"
title = "Synthetic PDF publication dates"
record_source = "press_office"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "reports"
hosts = ["reports.example.test"]
seeds = [{kind = "list", url = "https://reports.example.test/list"}]
follow = ["[.]pdf$"]
[sites.extraction]
timezone = "Asia/Tokyo"
language = "ja"
""")
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "synthetic-fixture"
sources = ["press_office"]
hosts = ["reports.example.test"]
decision = "collect"
robots = "obey"
""")
        (bodies / "list").write_text("""
<a href="/first.pdf">Published report</a>
<a href="/2026/11/25/second.pdf">Report in a dated directory</a>
<a href="/2026/11/25/third.pdf">Release 2026-11-23</a>
""")
        (bodies / "pdf").write_bytes(b"%PDF-1.4\nsynthetic bytes for the PDF worker protocol")
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        paths = [("/list", "list", "text/html"), ("/robots.txt", "robots", "text/plain"),
                 ("/first.pdf", "pdf", "application/pdf"), ("/2026/11/25/second.pdf", "pdf", "application/pdf"),
                 ("/2026/11/25/third.pdf", "pdf", "application/pdf")]
        (replay / "index.jsonl").write_text("\n".join(json.dumps({
            "url": "https://reports.example.test" + path, "status": 200, "body": body,
            "headers": {"content-type": mime},
        }) for path, body, mime in paths))
        worker = root / "worker.py"
        worker.write_text("""import json
import sys

for line in sys.stdin:
    request = json.loads(line)
    response = {"schema": request["schema"], "id": request["id"], "ok": True}
    if request["op"] == "hello":
        response["ops"] = ["pdf_text"]
    else:
        assert request["op"] == "pdf_text"
        response["text"] = "Published 2026-12-03 15:45. The PDF text carries its own date."
        response["links"] = ["https://evidence.example.test/report#section"]
    print(json.dumps(response), flush=True)
""")
        sock = root / "collector.sock"
        command = [
            binary, "api", *press_office(root), "--socket", str(sock), "--specs", str(specs), "--state", str(root / "state"),
            "--out", str(out), "--allow-sources", "press_office", "--decisions", str(decisions),
            "--replay", str(replay), "--worker", f"{sys.executable} {worker}",
        ]
        with service(command, sock):
            cfg = request(sock, "configurations", {"id": "reports", "mode": "standing", "recipe": "pdf-reports"}, 201)
            started = request(sock, "collections", {
                "configuration_id": "reports", "revision": cfg["revision"], "idempotency_key": "reports",
                "run_now": True,
            }, 202)
            route = f"collections/{started['id']}/runs/{started['active_run']}"
            receipt = wait_until(lambda: request(sock, route), lambda row: "receipt" in row)["receipt"]
            assert receipt["feed"]["written"] == 3 and not receipt["refusals"], receipt
        rows = {}
        for batch in out.rglob("*.items.jsonl.gz"):
            with gzip.open(batch, "rt", encoding="utf-8") as stream:
                for row in map(json.loads, stream):
                    assert row["watch"]["links"] == ["https://evidence.example.test/report#section"]
                    assert row["watch"]["extraction"] == "pdf"
                    rows[row["url"].rsplit("/", 1)[-1]] = row
        first = rows["first.pdf"]
        assert first["published_at"] == "2026-12-03T15:45:00+09:00"
        assert first["watch"]["published_precision"] == "minute"
        assert rows["second.pdf"]["published_at"].startswith("2026-11-25")
        assert rows["third.pdf"]["published_at"].startswith("2026-11-23")


def test_overlapping_publisher_routes_settle_one_article_version(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        recipes, state, output, replay = (root / name for name in ("specs", "state", "out", "replay"))
        recipes.mkdir()
        output.mkdir()
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        (recipes / "paper.toml").write_text("""schema = "ghimera.watch/2"
watch_id = "paper"
title = "Synthetic publisher"
record_source = "official_media"
schedule = "0 0 29 2 *"
publisher_articles = true
[publisher_limits]
max_discovery_requests = 10
max_articles = 10
[[sites]]
site_id = "paper"
hosts = ["paper.example.test"]
seeds = [
    {kind = "item", url = "https://paper.example.test/shared"},
    {kind = "item", url = "https://paper.example.test/neighbor"},
]
[[sites]]
site_id = "paper-feature"
hosts = ["paper.example.test"]
seeds = [{kind = "item", url = "https://paper.example.test/shared"}]
""")
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "publisher"
sources = ["official_media"]
hosts = ["paper.example.test"]
decision = "collect"
robots = "obey"
""")
        shared = "https://paper.example.test/shared"
        neighbor = "https://paper.example.test/neighbor"

        def write_fixtures(citation):
            (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
            context = "This synthetic report preserves source information across delivery boundaries. " * 4
            (bodies / "shared").write_text(
                f'<article><h1>Shared report</h1><p>{context}<a href="{citation}">reference</a>.</p></article>'
            )
            (bodies / "neighbor").write_text(
                f"<article><h1>Neighboring report</h1><p>{context}</p></article>"
            )
            (replay / "index.jsonl").write_text("".join(
                json.dumps({"url": url, "status": 200, "body": body,
                            "headers": {"content-type": mime}}) + "\n"
                for url, body, mime in (("https://paper.example.test/robots.txt", "robots", "text/plain"),
                                        (shared, "shared", "text/html"), (neighbor, "neighbor", "text/html"))
            ))

        def delivered(receipt, destination, count, duplicates):
            feed = receipt["feed"]
            assert feed["written"] == count and not feed["delivery_pending"], receipt
            assert sum(batch["duplicates"] for batch in feed["batches"]) == duplicates
            results = []
            for batch in feed["batches"]:
                for entry in batch["keys"]:
                    with gzip.open(destination / entry["key"], "rt", encoding="utf-8") as stream:
                        results.extend(map(json.loads, stream))
            assert len(results) == count
            return {row["item_id"]: row for row in results}

        sock = root / "collector.sock"
        command = [
            binary, "api", "--socket", str(sock), "--specs", str(recipes), "--state", str(state),
            "--out", str(output), "--allow-sources", "official_media", "--decisions", str(decisions),
            "--replay", str(replay),
        ]

        def wait_run(collection, run):
            route = f"collections/{collection}/runs/{run}"
            return wait_until(lambda: request(sock, route), lambda row: "receipt" in row)["receipt"]

        citation = "https://evidence.example.test/reference#first"
        write_fixtures(citation)
        with service(command, sock):
            for mode in ("standing", "mission"):
                budget = {"max_requests": 100, "max_seconds": 45} if mode == "mission" else {}
                configuration = request(sock, "configurations", {
                    "id": mode, "mode": mode, "recipe": "paper", **budget,
                }, 201)
                started = request(sock, "collections", {
                    "configuration_id": mode, "revision": configuration["revision"], "idempotency_key": mode,
                    **({"run_now": True} if mode == "standing" else {}),
                }, 202)
                ident = started["id"]
                destination = output if mode == "standing" else state / "missions" / ident
                rows = delivered(wait_run(ident, started["active_run"]), destination, 2, 1)
                assert rows.keys() == {shared, neighbor}
                assert rows[shared]["version"] == 1 and rows[shared]["watch"]["links"] == [citation]
                if mode == "standing":
                    standing = ident
            assert request(sock, "metrics")["outbox"] == {"entries": 0, "items": 0, "reservations": 0}

        corrected = "https://evidence.example.test/reference#correction"
        write_fixtures(corrected)
        with service(command, sock):
            route = f"collections/{standing}/actions"
            changed = request(sock, route, {"action": "run_now", "idempotency_key": "changed"}, 202)
            rows = delivered(wait_run(standing, changed["id"]), output, 1, 1)
            assert rows.keys() == {shared}
            assert rows[shared]["version"] == 2 and rows[shared]["watch"]["links"] == [corrected]
            repeat = request(sock, route, {"action": "run_now", "idempotency_key": "unchanged"}, 202)
            assert delivered(wait_run(standing, repeat["id"]), output, 0, 0) == {}
            assert request(sock, "metrics")["outbox"] == {"entries": 0, "items": 0, "reservations": 0}


def write_render_replay_worker(root):
    worker = root / "worker.py"
    worker.write_text('''import base64, hashlib, json, sys
from pathlib import Path

for line in sys.stdin:
    command = json.loads(line)
    envelope = {key: command[key] for key in ("schema", "id")}
    if command["op"] == "hello":
        print(json.dumps(dict(envelope, ok=True, ops=["render"])), flush=True)
        continue
    assert command["op"] == "render"
    original = base64.b64decode(command["body_b64"])
    path = Path(__file__).with_name("render-overrides.json")
    overrides = json.loads(path.read_text()) if path.exists() else {}
    html = overrides.get(command["final_url"], original.decode())
    print(json.dumps(dict(envelope, ok=True, html=html, resources=0, resources_refused=0,
                          config_digest="a" * 64, browser_sha256="b" * 64, driver_revision="fixture",
                          source_sha256=hashlib.sha256(original).hexdigest(),
                          html_sha256=hashlib.sha256(html.encode()).hexdigest())), flush=True)
''')
    return worker


def test_rendered_barriers_keep_the_affected_route_pending(binary):
    for mode in ("standing", "mission"):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, output = root / "c.sock", root / "state", root / "out"
            hosts = {"listing.test": ("list", "/list"), "article.test": ("item", "/story"),
                     "public.test": ("item", "/story")}
            recipe = '''schema = "ghimera.watch/2"
watch_id = "rendered-barriers"
record_source = "web_news"
title = "Synthetic rendered publishers"
schedule = "0 0 29 2 *"
publisher_articles = true
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
blocked_retry_seconds = 60
'''
            pages = []

            def replay(host, path, body, media="text/html"):
                name = f"page-{len(pages)}"
                (root / "bodies" / name).write_text(body)
                pages.append({"url": f"https://{host}{path}", "status": 200, "body": name,
                              "headers": {"content-type": media}})

            (root / "bodies").mkdir()
            for host, (kind, seed) in hosts.items():
                recipe += f'''
[[sites]]
site_id = "{host.split('.')[0]}"
hosts = ["{host}"]
seeds = [{{url = "https://{host}{seed}", kind = "{kind}"}}]
follow = ["/story$"]
render_html = {str(host != 'public.test').lower()}
[sites.extraction]
body = ["article"]
min_body_chars = 1
'''
                replay(host, "/robots.txt", "User-agent: *\nAllow: /\n", "text/plain")
                replay(host, "/story", f"<title>Public story</title><article>Published by {host}.</article>")
            replay("listing.test", "/list", '<a href="/story">Public story</a>')
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, pages)))
            (root / "watch.toml").write_text(recipe)
            (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "rendered-barriers"
sources = ["web_news"]
hosts = ["listing.test", "article.test", "public.test"]
decision = "collect"
robots = "obey"
''')
            worker = write_render_replay_worker(root)
            overrides = root / "render-overrides.json"
            overrides.write_text(json.dumps({
                "https://listing.test/list": '<a href="/story">Sign in to continue</a><input type="password">',
                "https://article.test/story": '<title>Verify you are human</title><article>Verification required.</article>',
            }))
            command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                       "--out", str(output), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                       "--allow-sources", "web_news", "--worker", f"{sys.executable} {worker}"]

            def finish(run_id):
                return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                  lambda row: "receipt" in row)["receipt"]

            def rerun(label):
                if mode == "mission":
                    queued = request(sock, route + "/rounds", {"round_id": label, "resume_recipe": True}, 202)
                else:
                    queued = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
                return finish(queued["id"])

            with service(command, sock):
                limits = {"max_requests": 30, "max_seconds": 100} if mode == "mission" else {}
                cfg = request(sock, "configurations", {"id": mode, "recipe": "watch", "mode": mode, **limits}, 201)
                options = {"await_rounds": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": cfg["revision"],
                                                           "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                destination = state / "missions" / collection["id"] if mode == "mission" else output
                first = finish(collection["active_run"])
                assert first["feed"]["written"] == 1, first["refusals"]
                observed = {row["host"]: row for row in first["hosts"]}
                assert observed["listing.test"]["blocked"] == "login_wall"
                assert observed["article.test"]["blocked"] == "challenge_not_solved"
                assert observed["listing.test"]["requests"] == 2  # robots and listing only
                held = rerun("during-hold")
                assert held["feed"]["written"] == 0 and "render" not in held.get("worker_calls", {})

            # Expire the fixture cooldowns while the daemon is stopped.
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as database, database:
                expired = database.execute("UPDATE hosts SET cooldown_until=0 WHERE blocked_reason IN (?, ?)",
                                           ("login_wall", "challenge_not_solved"))
                assert expired.rowcount == 2
            overrides.unlink()
            with service(command, sock):
                resumed = rerun("public-again")
                assert resumed["feed"]["written"] == 2 and not resumed["refusals"], resumed
                rows = [json.loads(line) for path in destination.rglob("*.items.jsonl.gz")
                        for line in gzip.decompress(path.read_bytes()).splitlines()]
                assert len(rows) == 3 and all(row["version"] == 1 for row in rows)
                assert {row["url"] for row in rows} == {f"https://{host}/story" for host in hosts}
                assert all(row["text"].startswith("Published by ") for row in rows)
                if mode == "mission":
                    assert not list(output.rglob("*.items.jsonl.gz"))


def test_publisher_rendering_keeps_article_evidence_and_scope(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        story = "https://publisher.test/story"
        recipe = '''schema = "ghimera.watch/2"
watch_id = "publisher-render"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 29 2 *"
publisher_articles = true
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[publisher_limits]
max_discovery_requests = 1
max_articles = 1
[[sites]]
site_id = "publisher"
hosts = ["publisher.test"]
seeds = [{url = "https://publisher.test/feed", kind = "feed"}]
follow = ["^https://publisher[.]test/story$"]
render_html = false
[sites.extraction]
body = ["article"]
min_body_chars = 1
'''
        (root / "plain.toml").write_text(recipe)
        rendered = recipe.replace("render_html = false", "render_html = true")
        (root / "rendered.toml").write_text(rendered)
        (root / "generated.toml").write_text(recipe.replace("render_html = false\n", ""))
        (root / "mission.toml").write_text(rendered.replace('/feed", kind = "feed"', '/map", kind = "sitemap"'))
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher-replay"
sources = ["web_news"]
hosts = ["publisher.test"]
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        original = ('<html lang="en"><head><meta charset="utf-8">'
                    '<base href="https://documents.test/"></head><h1>Fixture</h1><article>'
                    'See <a href="/citation?edition=1#summary">summary</a> and '
                    '<a href="/citation?edition=1#結果">results</a>. '
                    '<a href="/citation?edition=1#summary">Repeat source</a>.'
                    '</article></html>')
        pages = {
            "robots.txt": ("text/plain", "User-agent: *\nDisallow: /private.js\n"),
            "feed": ("application/atom+xml", '<feed xmlns="http://www.w3.org/2005/Atom">'
                     '<entry xml:base="/archive/"><link rel="self" href="/feed"/>'
                     '<link xml:base="../" rel="alternate" href="story#navigation"/>'
                     '<published>2026-12-03</published></entry></feed>'),
            "map": ("application/xml", f"<urlset><url><loc>{story}</loc><published>2026-12-03</published></url></urlset>"),
            "story": ("text/html", original),
            "article.js": ("application/javascript", "/citation?edition=1#summary"),
            "private.js": ("application/javascript", "not authorized"),
        }
        entries = []
        for path, (media, body) in pages.items():
            (bodies / path).write_text(body)
            entries.append(dict(url="https://publisher.test/" + path, status=200, body=path,
                                headers={"content-type": media, "etag": '"fixture"'}))
        (root / "index.jsonl").write_text("\n".join(map(json.dumps, entries)))
        worker = root / "worker.py"
        worker.write_text('''import base64
import hashlib
import json
import sys

for line in sys.stdin:
    request = json.loads(line)
    envelope = {key: request[key] for key in ("schema", "id")}
    if request["op"] == "hello":
        print(json.dumps(dict(envelope, ok=True, ops=["render"])), flush=True)
        continue
    assert request["op"] == "render" and request["final_url"] == "https://publisher.test/story"
    for url, allowed in (("https://unscoped.test/source.js", False),
                         ("https://publisher.test/private.js", False),
                         ("https://publisher.test/article.js", True)):
        print(json.dumps(dict(envelope, resource=url, max_bytes=1024)), flush=True)
        resource = json.loads(sys.stdin.readline())
        assert resource["ok"] is allowed, resource
    original = base64.b64decode(request["body_b64"])
    href = base64.b64decode(resource["body_b64"]).decode()
    html = original.decode().replace("/citation?edition=1#summary", href)
    print(json.dumps(dict(envelope, ok=True, html=html, resources=3, resources_refused=2,
                          config_digest="a" * 64, browser_sha256="b" * 64, driver_revision="fixture",
                          source_sha256=hashlib.sha256(original).hexdigest(),
                          html_sha256=hashlib.sha256(html.encode()).hexdigest())), flush=True)
''')
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news", "--reload-decisions"]
        definition = {"id": "standing", "mode": "standing", "recipe": "plain"}

        def receipt(route, run_id):
            return wait_until(lambda: request(sock, route + "/runs/" + run_id), lambda row: "receipt" in row)["receipt"]

        def follow_run(route, key):
            run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
            return receipt(route, run["id"])

        def rows(destination):
            return sorted((json.loads(gzip.decompress(path.read_bytes()))
                           for path in destination.rglob("*.items.jsonl.gz")), key=lambda row: row["version"])

        with service(command, sock):
            assert not request(sock, "capabilities")["publisher_render_html"]
            config = request(sock, "configurations", definition, 201)
            started = request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                    "idempotency_key": "plain", "run_now": True}, 202)
            route = f"collections/{started['id']}"
            assert receipt(route, started["active_run"])["feed"]["written"] == 1
            refresh = {"recipe": "rendered", "expected_revision": config["revision"], "idempotency_key": "render"}
            assert request(sock, route + "/publisher-refresh", refresh, 409)["error"] == "recipe_requires_browser_worker"

        with service(command + ["--worker", f"{sys.executable} {worker}"], sock):
            assert request(sock, "capabilities")["publisher_render_html"]
            upgraded = request(sock, route + "/publisher-refresh", refresh, 202)
            retained = request(sock, route + "/publisher-refresh", {"recipe": "generated", "idempotency_key": "generated",
                               "expected_revision": upgraded["revision"]}, 202)
            assert retained["revision"] == upgraded["revision"]
            first_render = follow_run(route, "rendered")
            assert first_render["feed"]["written"] == 1 and first_render["worker_calls"]["render"]["answered"] == 1
            assert {entry["reason"] for entry in first_render["refusals"]} == {
                "browser_resource_out_of_scope", "robots_disallowed",
            }
            assert first_render["publisher_budget"]["article_requests"] == 1
            before, first = rows(root / "out")
            assert before["item_id"] == first["item_id"] == story
            assert before["text"] == first["text"] and first["published_at"] == "2026-12-03"
            assert before["watch"]["links"] == first["watch"]["links"] == [
                "https://documents.test/citation?edition=1#summary",
                "https://documents.test/citation?edition=1#%E7%B5%90%E6%9E%9C",
            ]
            assert first["version"] == 2 and first["watch"]["extraction"] == "publisher_rendered_html"
            evidence = first["provider_record"]
            assert evidence["raw"]["sha256"] == evidence["render"]["source_sha256"] == hashlib.sha256(original.encode()).hexdigest()
            assert evidence["render"]["resources_refused"] == 2

            feed = bodies / "feed"
            feed.write_text(feed.read_text() + "\n<!-- rediscover for a second read -->")
            unchanged = follow_run(route, "unchanged")
            assert unchanged["items_unchanged"] == 1 and unchanged["feed"]["written"] == 0
            feed.write_text(feed.read_text() + "\n<!-- rediscover after script update -->")
            (bodies / "article.js").write_text("/citation?edition=1#updated-summary")
            assert follow_run(route, "changed")["feed"]["written"] == 1
            latest = rows(root / "out")[-1]
            assert latest["version"] == 3 and latest["item_id"] == story and latest["text"] == first["text"]
            assert latest["watch"]["links"] == [
                "https://documents.test/citation?edition=1#updated-summary",
                "https://documents.test/citation?edition=1#%E7%B5%90%E6%9E%9C",
            ]

            cfg = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "mission",
                                                   "max_requests": 4, "max_seconds": 30}, 201)
            mission = request(sock, "collections", {"configuration_id": cfg["id"], "revision": cfg["revision"],
                                                    "idempotency_key": "mission"}, 202)
            completed = receipt(f"collections/{mission['id']}", mission["active_run"])
            assert completed["feed"]["written"] == 1 and completed["publisher_budget"]["discovery_requests"] == 1
            private, = rows(root / "state" / "missions" / mission["id"])
            assert private["item_id"] == story and private["published_at"] == "2026-12-03"
            assert private["watch"]["links"] == latest["watch"]["links"]
            assert len(rows(root / "out")) == 3

            db_path = root / "state" / "watch-state.sqlite3"
            with contextlib.closing(sqlite3.connect(db_path)) as db:
                assert db.execute("SELECT etag, last_modified FROM items WHERE watch_id=? AND item_id=?",
                                  ("publisher-render", story)).fetchone() == ("", "")
            disabled = request(sock, route + "/publisher-refresh", {"recipe": "plain", "idempotency_key": "disable",
                               "expected_revision": retained["revision"]}, 202)
            assert disabled["revision"] != retained["revision"]
            plain = follow_run(route, "plain-again")
            assert plain["feed"]["written"] == 1 and "render" not in plain["worker_calls"]
            restored = rows(root / "out")[-1]
            assert restored["version"] == 4 and restored["item_id"] == story
            assert restored["watch"]["links"] == before["watch"]["links"]
            assert "render" not in restored["provider_record"]

        raw_key = evidence["raw"]["key"]
        assert gzip.decompress((root / "out" / raw_key).read_bytes()) == original.encode()


def test_publisher_discovery_rechecks_an_unchanged_feed_at_a_new_url(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        origin = "https://publisher.test"
        seed = origin + "/feed"
        (root / "publisher.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "publisher-moved-feed"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 29 2 *"
publisher_articles = true
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[[sites]]
site_id = "publisher"
hosts = ["publisher.test"]
seeds = [{{url = "{seed}", kind = "feed"}}]
follow = ["^https://publisher[.]test/(?:edition-[ab]/)?story$"]
[sites.extraction]
body = ["article"]
min_body_chars = 1
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher-replay"
sources = ["web_news"]
hosts = ["publisher.test"]
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        feed = '<rss><channel><item><link>story</link><pubDate>2026-12-03</pubDate></item></channel></rss>'
        (bodies / "feed").write_text(feed)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "story").write_text('<h1>Edition</h1><article>See <a href="#note">the note</a>.</article>')
        state = root / "state"
        state.mkdir(mode=0o700)
        db_path = state / "watch-state.sqlite3"
        page_prefix = "publisher:publisher-moved-feed:publisher "
        with contextlib.closing(sqlite3.connect(db_path)) as db, db:
            db.execute("CREATE TABLE pages (url TEXT PRIMARY KEY, etag TEXT NOT NULL DEFAULT '',"
                       " last_modified TEXT NOT NULL DEFAULT '', body_sha256 TEXT NOT NULL DEFAULT '',"
                       " checked_at REAL NOT NULL)")
            db.execute("INSERT INTO pages VALUES (?,?,?,?,?)",
                       (page_prefix + seed, '"legacy"', "", hashlib.sha256(feed.encode()).hexdigest(), 0.0))

        def replay(path, etag, status=200):
            entries = [dict(url=origin + "/robots.txt", status=200, body="robots"),
                       dict(url=origin + path, status=status, body="feed", headers={
                           "content-type": "application/rss+xml", "etag": etag,
                       })]
            if path != "/feed":
                entries.append(dict(url=seed, status=302, body="feed", headers={"location": path}))
            if status == 200:
                entries.append(dict(url=origin + path.rsplit("/", 1)[0] + "/story", status=200,
                                    body="story", headers={"content-type": "text/html"}))
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, entries)))

        def receipt(route, run_id):
            return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                              lambda row: "receipt" in row)["receipt"]

        def follow_run(route, key):
            result = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
            return receipt(route, result["id"])

        def article_ids(destination):
            return {json.loads(gzip.decompress(path.read_bytes()))["item_id"]
                    for path in destination.rglob("*.items.jsonl.gz")}

        def checkpoint():
            with contextlib.closing(sqlite3.connect(db_path)) as db:
                return db.execute("SELECT response_url,etag,body_sha256 FROM pages WHERE url=?",
                                  (page_prefix + "discovery " + seed,)).fetchone()

        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news"]
        replay("/edition-a/feed", '"shared"')
        with service(command, sock):
            config = request(sock, "configurations", {"id": "standing", "mode": "standing", "recipe": "publisher"}, 201)
            standing = request(sock, "collections", {"configuration_id": "standing", "revision": config["revision"],
                                                     "idempotency_key": "start", "run_now": True}, 202)
            route = f"collections/{standing['id']}"
            assert receipt(route, standing["active_run"])["feed"]["written"] == 1
            repeated = follow_run(route, "repeat-first-location")
            assert repeated["feed"]["written"] == 0 and repeated["sites"]["publisher"]["list_unchanged"] == 1
        raw_digest = hashlib.sha256(feed.encode()).hexdigest()
        assert checkpoint() == (origin + "/edition-a/feed", "", raw_digest)

        replay("/edition-b/feed", '"shared"')
        with service(command, sock):
            moved = follow_run(route, "second-location")
            assert moved["feed"]["written"] == 1, moved
            config = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "publisher",
                                                     "max_requests": 5, "max_seconds": 30}, 201)
            mission = request(sock, "collections", {"configuration_id": "mission", "revision": config["revision"],
                                                    "idempotency_key": "mission"}, 202)
            assert receipt(f"collections/{mission['id']}", mission["active_run"])["feed"]["written"] == 1
            assert article_ids(root / "state" / "missions" / mission["id"]) == {origin + "/edition-b/story"}
        assert checkpoint() == (origin + "/edition-b/feed", "", raw_digest)

        replay("/edition-b/feed", '"shared"', status=304)
        with service(command, sock):
            refused = follow_run(route, "unsolicited-304")
            assert refused["feed"]["written"] == 0
            assert any(entry["reason"] == "list_unavailable" for entry in refused["refusals"]), refused
        assert checkpoint() == (origin + "/edition-b/feed", "", raw_digest)

        replay("/feed", '"original"')
        with service(command, sock):
            assert follow_run(route, "direct-location")["feed"]["written"] == 1
        assert checkpoint() == (seed, '"original"', raw_digest)
        replay("/feed", '"updated-validator"')
        with service(command, sock):
            assert follow_run(route, "repeat-direct")["feed"]["written"] == 0
        assert checkpoint() == (seed, '"updated-validator"', raw_digest)
        replay("/feed", '"updated-validator"', status=304)
        with service(command, sock):
            conditional = follow_run(route, "direct-304")
            assert conditional["feed"]["written"] == 0 and not conditional["refusals"], conditional
            assert conditional["sites"]["publisher"]["list_not_modified"] == 1
        assert article_ids(root / "out") == {origin + path for path in ("/edition-a/story", "/edition-b/story", "/story")}
        with contextlib.closing(sqlite3.connect(db_path)) as db:
            assert db.execute("SELECT etag,body_sha256 FROM pages WHERE url=?",
                              (page_prefix + seed,)).fetchone() == ('"legacy"', raw_digest)


def test_publisher_rejects_validators_from_a_redirected_article_or_sitemap(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        origin = "https://publisher.test"
        story, sitemap = origin + "/story", origin + "/map"
        (root / "publisher.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "publisher-validators"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 29 2 *"
publisher_articles = true
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[publisher_limits]
max_discovery_requests = 2
max_articles = 3
[[sites]]
site_id = "publisher"
hosts = ["publisher.test"]
seeds = [{{url = "{story}", kind = "item"}}, {{url = "{sitemap}", kind = "sitemap"}}]
follow = ["^https://publisher[.]test/(?:story|listed-[ab])$"]
[sites.extraction]
body = ["article"]
min_body_chars = 1
[sites.publisher_comments]
row = ".comment"
id_attribute = "data-id"
body = "p"
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher-replay"
sources = ["web_news"]
hosts = ["publisher.test"]
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "listed").write_text("<h1>Listed article</h1><article>Source evidence.</article>")

        def replay(edition, *, redirected=False, status=200):
            entries = [dict(url=origin + "/robots.txt", status=200, body="robots")]
            for url, body, media in ((story, "story", "text/html"), (sitemap, "sitemap", "application/xml")):
                captured = url + "-destination" if redirected else url
                entries.append(dict(url=captured, status=status, body=body, headers={
                    "content-type": media, "etag": f'"{edition}"',
                }))
                if redirected:
                    entries.append(dict(url=url, status=302, body=body, headers={"location": captured}))
            listed = origin + f"/listed-{edition}"
            (bodies / "sitemap").write_text(f"<urlset><url><loc>{listed}</loc></url></urlset>")
            (bodies / "story").write_text(
                f"<h1>News</h1><article>Report {edition}."
                '<div class="comment" data-id="reply"><p>Public response.</p></div></article>'
            )
            entries.append(dict(url=listed, status=200, body="listed", headers={"content-type": "text/html"}))
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, entries)))

        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news"]

        def receipt(route, run_id):
            return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                              lambda row: "receipt" in row)["receipt"]

        def follow_run(route, key):
            result = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": key}, 202)
            return receipt(route, result["id"])

        replay("a", redirected=True)
        with service(command, sock):
            config = request(sock, "configurations", {"id": "standing", "mode": "standing", "recipe": "publisher"}, 201)
            standing = request(sock, "collections", {"configuration_id": "standing", "revision": config["revision"],
                                                     "idempotency_key": "start", "run_now": True}, 202)
            route = f"collections/{standing['id']}"
            initial = receipt(route, standing["active_run"])
            assert initial["feed"]["written"] == 3, initial

        # A prior 0.5.0 build may already have stored the destination's ETags.
        with contextlib.closing(sqlite3.connect(root / "state" / "watch-state.sqlite3")) as db, db:
            assert db.execute("SELECT etag FROM items WHERE item_id=?", (story,)).fetchone() == ("",)
            assert db.execute("SELECT etag FROM native_publisher_sitemaps WHERE url=?", (sitemap,)).fetchone() == ("",)
            db.execute("UPDATE items SET etag=? WHERE item_id=?", ('"a"', story))
            db.execute("UPDATE native_publisher_sitemaps SET etag=? WHERE url=?", ('"a"', sitemap))
        replay("a", status=304)
        with service(command, sock):
            refused = follow_run(route, "unsolicited")
            assert refused["feed"]["written"] == 0, refused
            assert {item["reason"] for item in refused["refusals"]} == {"item_unavailable", "sitemap_unreadable"}, refused

        replay("b")
        with service(command, sock):
            recovered = follow_run(route, "direct")
            assert recovered["feed"]["written"] == 3, recovered
        replay("b", status=304)
        with service(command, sock):
            conditional = follow_run(route, "conditional")
            assert conditional["feed"]["written"] == 0 and not conditional["refusals"], conditional
            assert conditional["sites"]["publisher"]["sitemap_not_modified"] == 1
            assert conditional["items_unchanged"] == 1, conditional
        replay("b", redirected=True, status=304)
        with service(command, sock):
            redirected = follow_run(route, "redirected-304")
            assert redirected["feed"]["written"] == 0, redirected
            assert {item["reason"] for item in redirected["refusals"]} == {"item_unavailable", "sitemap_unreadable"}
        rows = [json.loads(line) for path in (root / "out").rglob("*.items.jsonl.gz")
                for line in gzip.decompress(path.read_bytes()).splitlines()]
        assert {row["version"] for row in rows if row["item_id"] == story} == {1, 2}
        comments = [row for row in rows if row["watch"].get("item_kind") == "comment"]
        assert len({row["item_id"] for row in comments}) == 1
        assert {row["version"] for row in comments} == {1, 2}
        assert all(row["thread"]["root_id"] == story for row in comments)
        assert {row["item_id"] for row in rows if row["item_id"].startswith(origin + "/listed-")} == {
            origin + "/listed-a", origin + "/listed-b",
        }


def test_publisher_redirects_honor_site_exclusions(binary, incumbent=None):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock, state, out = (root / name for name in ("api.sock", "state", "out"))
        origin = "https://publisher.test"
        story = origin + "/story"
        (root / "publisher.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "publisher-stop"
title = "Synthetic publisher routes"
record_source = "web_news"
schedule = "0 0 29 2 *"
publisher_articles = true
[[sites]]
site_id = "publisher"
hosts = ["publisher.test"]
max_pages_per_run = 4
seeds = [
    {{url = "{origin}/feed", kind = "feed"}},
    {{url = "{origin}/maps", kind = "sitemap"}},
    {{url = "{origin}/front", kind = "list"}},
    {{url = "{story}", kind = "item"}},
]
follow = ['^https://publisher[.]test/articles/']
stop = ['/held(?:[/?]|$)']
[sites.extraction]
body = ["article"]
min_body_chars = 1
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher-fixture"
sources = ["web_news"]
hosts = ["publisher.test"]
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "empty").write_text("")

        def show(edition, directory):
            entries = []

            def response(path, status, body, **headers):
                entries.append(dict(url=origin + path, status=status, body=body, headers=headers))

            response("/robots.txt", 200, "robots", **{"content-type": "text/plain"})
            for name in ("feed", "maps", "front", "story"):
                target = f"/{directory}/{name}"
                response(f"/{name}", 302, "empty", location=f"/relay/{name}")
                response(f"/relay/{name}", 302, "empty", location=target)
                article = f"/articles/{name}-{edition}"
                if name == "feed":
                    mime = "application/rss+xml"
                    document = f"<rss><channel><item><link>{article}</link></item></channel></rss>"
                elif name == "maps":
                    mime = "application/xml"
                    document = f"<urlset><url><loc>{article}</loc></url></urlset>"
                elif name == "front":
                    mime = "text/html"
                    document = f'<a href="{article}">Listing article</a>'
                else:
                    mime = "text/html"
                    document = f'<article>Direct report {edition} <a href="/cite/{edition}">Citation</a></article>'
                (bodies / name).write_text(document)
                response(target, 200, name, **{"content-type": mime, "etag": f'"{edition}"'})
                if name != "story":
                    filename = "article-" + name
                    (bodies / filename).write_text(
                        f'<article>{name} report {edition} <a href="/cite/{edition}">Citation</a></article>'
                    )
                    response(article, 200, filename, **{"content-type": "text/html"})
            (root / "index.jsonl").write_text("".join(json.dumps(entry) + "\n" for entry in entries))

        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news"]

        def finish(route, run):
            return wait_until(lambda: request(sock, f"{route}/runs/{run}"), lambda row: "receipt" in row)["receipt"]

        def collect(route, mode, label):
            if mode == "standing":
                run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
            else:
                run = request(sock, route + "/rounds", {"round_id": label, "resume_recipe": True}, 202)
            return finish(route, run["id"])

        watch = {}
        show("initial", "open")
        with service([incumbent, *command[1:]] if incumbent else command, sock):
            for mode in ("standing", "mission"):
                limits = {"max_requests": 70, "max_seconds": 90} if mode == "mission" else {}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "publisher", **limits}, 201)
                options = {"await_rounds": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                             "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                initial = finish(route, collection["active_run"])
                assert initial["feed"]["written"] == 4, (mode, initial)
                watch[mode] = (route, out if mode == "standing" else state / "missions" / collection["id"])

        show("excluded", "held")
        with service(command, sock):
            for mode, (route, _) in watch.items():
                refused = collect(route, mode, "site-stop")
                assert refused["feed"]["written"] == 0, (mode, refused)
                assert {(entry["reason"], entry["url"]) for entry in refused["refusals"]} == {
                    ("redirect_out_of_scope", origin + "/" + route_name)
                    for route_name in ("feed", "maps", "front", "story")
                }, refused
                assert 8 <= sum(host["requests"] for host in refused["hosts"]) <= 9, refused

        show("recovered", "open")
        with service(command, sock):
            for mode, (route, _) in watch.items():
                recovered = collect(route, mode, "allowed-again")
                assert recovered["feed"]["written"] == 4 and not recovered["refusals"], recovered
                assert collect(route, mode, "repeat")["feed"]["written"] == 0

        for _, folder in watch.values():
            rows = [json.loads(line) for path in folder.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(path.read_bytes()).splitlines()]
            assert len(rows) == 8
            assert {(row["item_id"], row["version"]) for row in rows} == {
                (origin + f"/articles/{name}-{edition}", 1)
                for name in ("feed", "maps", "front") for edition in ("initial", "recovered")
            } | {(story, 1), (story, 2)}
            assert all(row["watch"]["links"] in [[origin + "/cite/initial"], [origin + "/cite/recovered"]] for row in rows)


def test_watch_redirects_honor_site_exclusions(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock, state, out = (root / name for name in ("api.sock", "state", "out"))
        origin = "https://outlet.test"
        mirror = "https://mirror.test"
        (root / "watch.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "outlet-stop"
title = "Synthetic outlet routes"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "outlet"
hosts = ["outlet.test", "mirror.test"]
seeds = [{{url = "{origin}/story", kind = "item"}}, {{url = "{origin}/steady", kind = "item"}}]
stop = ['/excluded(?:[/?]|$)']
[sites.extraction]
body = ["article"]
min_body_chars = 1
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "outlet-fixture"
sources = ["outlet_fetch"]
hosts = ["outlet.test", "mirror.test"]
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "empty").write_text("")
        (bodies / "steady").write_text("<article>Independent report remains available.</article>")
        (bodies / "public").write_text('<article>Admitted report <a href="/excluded/reference">Citation</a></article>')
        (bodies / "excluded").write_text("<article>Excluded report.</article>")

        def route_to(destination):
            entries = []
            for host in (origin, mirror):
                entries.append(dict(url=host + "/robots.txt", status=200, body="robots",
                                    headers={"content-type": "text/plain"}))
            for path, target in (("/story", origin + "/relay"), ("/relay", destination)):
                entries.append(dict(url=origin + path, status=302, body="empty", headers={"location": target}))
            for url, body in ((origin + "/steady", "steady"), (mirror + "/public", "public"),
                              (origin + "/public", "public"), (origin + "/excluded/story", "excluded")):
                entries.append(dict(url=url, status=200, body=body, headers={"content-type": "text/html"}))
            (root / "index.jsonl").write_text("".join(json.dumps(entry) + "\n" for entry in entries))

        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "outlet_fetch"]

        def finish(route, run):
            return wait_until(lambda: request(sock, f"{route}/runs/{run}"), lambda row: "receipt" in row)["receipt"]

        def rerun(route, mode, label):
            if mode == "standing":
                step = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
            else:
                step = request(sock, route + "/rounds", {"round_id": label, "resume_recipe": True}, 202)
            return finish(route, step["id"])

        route_to(origin + "/excluded/story")
        collections = {}
        with service(command, sock):
            for mode in ("standing", "mission"):
                budget = {"max_requests": 40, "max_seconds": 90} if mode == "mission" else {}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "watch", **budget}, 201)
                options = {"await_rounds": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                             "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                result = finish(route, collection["active_run"])
                assert result["feed"]["written"] == 1, result
                assert [(item["reason"], item["url"]) for item in result["refusals"]] == [
                    ("redirect_out_of_scope", origin + "/story"),
                ], (mode, result)
                assert 3 <= sum(host["requests"] for host in result["hosts"]) <= 4, result
                collections[mode] = (route, out if mode == "standing" else state / "missions" / collection["id"])

        route_to(mirror + "/public")
        with service(command, sock):
            standing = rerun(collections["standing"][0], "standing", "allowed-mirror")
            assert standing["feed"]["written"] == 1 and not standing["refusals"], standing
            mission = rerun(collections["mission"][0], "mission", "mission-origin")
            assert mission["feed"]["written"] == 0, mission
            assert [item["reason"] for item in mission["refusals"]] == ["redirect_out_of_scope"], mission
            assert not any(host["host"] == "mirror.test" and host["requests"] for host in mission["hosts"]), mission

        route_to(origin + "/public")
        with service(command, sock):
            recovered = rerun(collections["mission"][0], "mission", "same-origin")
            assert recovered["feed"]["written"] == 1 and not recovered["refusals"], recovered
            duplicate = rerun(collections["mission"][0], "mission", "repeat")
            assert duplicate["feed"]["written"] == 0 and not duplicate["refusals"], duplicate

        for mode, (_, folder) in collections.items():
            rows = [json.loads(line) for path in folder.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(path.read_bytes()).splitlines()]
            assert len(rows) == 2
            redirected, = (row for row in rows if row["url"] == origin + "/story")
            expected_host = mirror if mode == "standing" else origin
            assert redirected["watch"]["final_url"] == expected_host + "/public"
            assert redirected["watch"]["links"] == [expected_host + "/excluded/reference"]


def test_publisher_budgets_rotate_sites_and_stop_at_the_delivery_cap(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        sites = ["pine", "oak", "willow", "maple"]
        sites_toml = [f'''[[sites]]
site_id = "{site}"
hosts = ["{site}.test"]
seeds = [{{url = "https://{site}.test/feed", kind = "feed"}}]
max_pages_per_run = 1
max_items_per_run = 1
''' for site in sites]
        (root / "budgeted.toml").write_text('''schema = "ghimera.watch/2"
watch_id = "budgeted"
title = "Synthetic publishers"
record_source = "web_news"
schedule = "0 0 29 2 *"
publisher_articles = true
[publisher_limits]
max_discovery_requests = 2
max_articles = 2
''' + "\n".join(sites_toml))
        hosts = json.dumps([site + ".test" for site in sites])
        (root / "decisions.toml").write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "test.publisher"
sources = ["web_news"]
hosts = {hosts}
decision = "collect"
robots = "obey"
''')
        bodies = root / "bodies"
        bodies.mkdir()
        fixtures = {
            "robots.txt": ("text/plain", "User-agent: *\nAllow: /\n"),
            "feed": ("application/rss+xml", "<rss><channel><item><link>/article</link></item></channel></rss>"),
            "article": ("text/html", "<article><p>" + "Original publisher material from an independent outlet. " * 6 + "</p></article>"),
        }
        for name, (_, body) in fixtures.items():
            (bodies / name).write_text(body)
        (root / "index.jsonl").write_text("\n".join(
            json.dumps({"url": f"https://{site}.test/{name}", "body": name, "status": 200,
                        "headers": {"content-type": mime}})
            for site in sites for name, (mime, _) in fixtures.items()
        ))
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news", "--daily-cap", "4", "--workers", "3"]

        def receipt(route):
            wait_until(lambda: request(sock, route), lambda row: "active_run" not in row)
            run = max(request(sock, route + "/runs")["items"], key=lambda row: row["id"])
            return request(sock, route + f"/runs/{run['id']}")["receipt"]

        for index in range(3):
            with service(command, sock):
                if index == 0:
                    config = request(sock, "configurations", {"id": "budgeted", "mode": "standing", "recipe": "budgeted"}, 201)
                    collection = request(sock, "collections", {"configuration_id": "budgeted", "revision": config["revision"],
                                                               "idempotency_key": "standing", "run_now": True}, 202)
                    route = f"collections/{collection['id']}"
                else:
                    request(sock, route + "/actions", {"action": "run_now", "idempotency_key": f"run-{index}"}, 202)
                report = receipt(route)
                budget = report["publisher_budget"]
                if index < 2:
                    expected = set(sites[2 * index:2 * index + 2])
                    assert set(report["sites"]) == expected, report
                    assert budget["discovery_requests"] == budget["article_requests"] == report["feed"]["written"] == 2, report
                    assert budget["discovery_deferred"] and budget["articles_deferred"], report
                else:
                    assert budget["delivery_deferred"] and not report["hosts"] and report["feed"]["written"] == 0, report


def test_publisher_refresh_keeps_active_revision_and_site_history(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        bodies = root / "bodies"
        bodies.mkdir()

        def recipe(name, routes, *, budget, schedule):
            (root / (name + ".toml")).write_text(f'''schema = "ghimera.watch/2"
watch_id = "web"
title = "Synthetic outlets"
record_source = "web_news"
schedule = "{schedule}"
publisher_articles = true
[publisher_limits]
max_discovery_requests = {budget}
max_articles = {budget}
''' + "\n".join(routes))

        def site(site_id, hosts, seed, *, max_items=1):
            return f'''[[sites]]
site_id = "{site_id}"
hosts = {json.dumps(hosts)}
seeds = [{{url = "{seed}", kind = "feed"}}]
max_items_per_run = {max_items}
'''

        recipe("initial", [site("pine", ["pine.test", "www.pine.test"], "https://pine.test/old-feed"),
                           site("oak", ["oak.test"], "https://oak.test/feed")], budget=3, schedule="0 0 29 2 *")
        recipe("refresh", [site("mc-pine", ["pine.test"], "https://pine.test/new-feed", max_items=2),
                           site("elm", ["elm.test"], "https://elm.test/feed")], budget=1, schedule="* * * * *")
        recipe("conflict", [site("merged", ["pine.test", "oak.test"], "https://pine.test/new-feed")],
               budget=1, schedule="* * * * *")

        decisions = root / "decisions.toml"

        def terms(hosts):
            staged = root / "decisions.tmp"
            staged.write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "test.publisher"
sources = ["web_news"]
hosts = {json.dumps(hosts)}
decision = "collect"
robots = "obey"
''')
            staged.replace(decisions)

        terms(["pine.test", "www.pine.test", "oak.test"])
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")

        def feed(*links):
            return "<rss><channel>" + "".join(f"<item><link>{link}</link></item>" for link in links) + "</channel></rss>"

        for name, url in [("new-feed", "/main"), ("oak-feed", "/oak"), ("elm-feed", "/elm")]:
            (bodies / name).write_text(feed(url))
        os.mkfifo(bodies / "old-feed")
        article = "<article><p>" + "Original publisher material from an independent outlet. " * 6 + "</p></article>"
        (bodies / "primary").write_text(article)
        (bodies / "article").write_text(article)
        index = [(f"{host}/robots.txt", "robots", "text/plain") for host in ("pine.test", "www.pine.test", "oak.test", "elm.test")]
        index.extend((url, name, "application/rss+xml") for url, name in [
            ("pine.test/old-feed", "old-feed"), ("pine.test/new-feed", "new-feed"),
            ("oak.test/feed", "oak-feed"), ("elm.test/feed", "elm-feed"),
        ])
        index.extend((url, name, "text/html") for url, name in [
            ("pine.test/main", "primary"), ("pine.test/waiting", "article"), ("www.pine.test/retired", "article"),
            ("oak.test/oak", "article"), ("elm.test/elm", "article"),
        ])
        (root / "index.jsonl").write_text("\n".join(json.dumps({
            "url": "https://" + url, "body": name, "status": 200, "headers": {"content-type": mime},
        }) for url, name, mime in index))
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(decisions),
                   "--reload-decisions", "--allow-sources", "web_news"]
        snapshot = root / "original.json"
        snapshot.write_text(json.dumps({
            "schema": "ghimera.external-collector-state/1", "day": datetime.now(timezone.utc).date().isoformat(),
            "written_today": 0, "cursor": {"seen": {}, "frontiers": {}},
        }))
        subprocess.run([binary, "import-publisher-state", "--state", str(root / "state"),
                        str(snapshot), str(root / "initial.toml")], check=True, capture_output=True, timeout=10)

        def open_feed():
            try:
                return os.open(bodies / "old-feed", os.O_WRONLY | os.O_NONBLOCK)
            except OSError as error:
                if error.errno != errno.ENXIO:
                    raise
                return None

        with service(command, sock):
            assert request(sock, "capabilities")["publisher_refresh_preview"]
            base = request(sock, "configurations", {"id": "web", "mode": "standing", "recipe": "initial"}, 201)
            watch = request(sock, "collections", {"configuration_id": "web", "revision": base["revision"],
                                                    "idempotency_key": "start", "run_now": True}, 202)
            route = f"collections/{watch['id']}"
            endpoint = route + "/publisher-refresh"
            proposal = {"recipe": "refresh", "expected_revision": base["revision"]}
            body = {**proposal, "idempotency_key": "refresh"}
            fd = wait_until(open_feed, lambda value: value is not None)
            with os.fdopen(fd, "w") as old_feed:
                def saved_identity():
                    with contextlib.closing(sqlite3.connect(root / "state/watch-state.sqlite3")) as db:
                        return db.execute(
                            "SELECT kind,id,value FROM native_control WHERE kind IN "
                            "('revision:web','publisher_host_owners:web','publisher_exact_hosts:web',"
                            "'publisher_site_profiles:web') ORDER BY kind,id"
                        ).fetchall()

                before = saved_identity()
                preview = request(sock, endpoint + "-preview", proposal)
                assert preview["watch_id"] == "web" and preview["record_source"] == "web_news"
                assert preview["current_spec_sha256"] == base["spec_sha256"] and preview["changed"]
                assert preview["spec_sha256"] != base["spec_sha256"] and saved_identity() == before
                assert request(sock, route) == watch
                assert request(sock, endpoint, {**body, "expected_spec_sha256": base["spec_sha256"]}, 409)[
                    "error"
                ] == "publisher_spec_digest_changed"
                assert request(sock, route) == watch and saved_identity() == before
                bad = {**body, "recipe": "conflict", "idempotency_key": "merge"}
                assert request(sock, endpoint, bad, 409)["error"] == "publisher_identity_conflict"
                body["expected_spec_sha256"] = preview["spec_sha256"]
                staged = request(sock, endpoint, body, 202)
                assert staged["active_run"] == watch["active_run"]
                assert staged["revision"] == base["revision"]
                assert request(sock, endpoint, body, 202) == staged
                assert request(sock, endpoint, {**body, "idempotency_key": "racer"}, 409)["error"] == "revision_conflict"
                revision = staged["pending_revision"]
                cfg = request(sock, f"configurations/web/revisions/{revision}")
                assert cfg["parent_revision"] == base["revision"] and "spec" not in cfg
                assert cfg["spec_sha256"] == preview["spec_sha256"]
                check = subprocess.run(
                    [binary, "preflight", "--inspect-state", str(root / "state"), "--allow-sources", "web_news",
                     "--decisions", str(decisions)],
                    capture_output=True, text=True, timeout=15,
                )
                assert check.returncode == 1, check
                current_check, pending_check = json.loads(check.stdout)["saved_collections"]
                assert current_check["revision"] == base["revision"] and current_check["ok"]
                assert pending_check["pending"] and pending_check["revision"] == revision and not pending_check["ok"]
                assert pending_check["spec_sha256"] == cfg["spec_sha256"]
                assert pending_check["seed_refusals"] == [
                    {"site_id": "elm", "seed": 1, "target": "seed", "reason": "terms_undecided"},
                ]
                assert request(sock, route)["active_run"] == watch["active_run"]
                terms(["pine.test", "elm.test"])
                old_feed.write(feed("/main", "/waiting", "https://www.pine.test/retired"))
            active = wait_until(lambda: request(sock, route), lambda value: "active_run" not in value)
            assert active["revision"] == revision and "pending_revision" not in active
            assert active["next_run_at"] == watch["next_run_at"]
            first = request(sock, f"{route}/runs/{watch['active_run']}")
            assert first["revision"] == base["revision"] and first["receipt"]["feed"]["written"] == 2, first

            # This run uses the new host decisions without restarting the daemon.
            second = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "second"}, 202)
            second = wait_until(lambda: request(sock, f"{route}/runs/{second['id']}"),
                                lambda value: value["state"] == "completed")
            assert second["revision"] == revision and second["receipt"]["feed"]["written"] == 2, second
            assert set(second["receipt"]["sites"]) == {"pine", "elm"}, second

        with service(command, sock):
            assert request(sock, route)["revision"] == revision
            (bodies / "primary").write_text(article.replace("Original", "Revised"))
            third = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "third"}, 202)
            wait_until(lambda: request(sock, f"{route}/runs/{third['id']}"), lambda value: value["state"] == "completed")

        observed = []
        for batch in (root / "out").rglob("*.items.jsonl.gz"):
            with gzip.open(batch, "rt") as stream:
                observed.extend((row["item_id"], row["version"], row["watch"]["site_id"]) for row in map(json.loads, stream))
        assert sorted(observed) == sorted([
            ("https://pine.test/main", 1, "pine"), ("https://pine.test/main", 2, "pine"),
            ("https://pine.test/waiting", 1, "pine"), ("https://elm.test/elm", 1, "elm"),
            ("https://oak.test/oak", 1, "oak"),
        ]), observed
        rollback = root / "rollback.json"
        export = subprocess.run([binary, "export-publisher-state", "--state", str(root / "state"),
                                 "--out", str(rollback), str(snapshot), str(root / "initial.toml")],
                                capture_output=True, text=True, timeout=10)
        assert export.returncode == 0, (export.stdout, export.stderr)
        exported = json.loads(rollback.read_text())
        assert set(exported["cursor"]["seen"]) == {url for url, _, _ in observed}
        assert set(exported["cursor"]["frontiers"]) == {"mc-pine", "elm"}
        assert exported["written_today"] == len(observed)


def test_publisher_extraction_refresh_reprojects_only_the_changed_outlet(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        bodies = root / "bodies"
        bodies.mkdir()
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "article").write_text(
            '<time class="published" datetime="2026-12-01T00:15:32.125">Local publication time</time>'
            '<p>Printed 2026-12-01T00:15:32.125</p>'
            '<div class="old"><p>By Desk Reporter</p>An old layout with marker <a href="/old-source">Old source</a></div>'
            '<div class="new"><p>Credit Desk Wire</p>A current layout with marker <a href="/new-source">New source</a></div>'
            '<div class="local-story"><p>Local byline Feature Reporter</p>An outlet layout '
            '<a href="/outlet-source">Outlet source</a></div>'
            '<div class="comment" data-id="one">'
            '<p class="message">Shared <a href="/shared-comment-source">comment source</a></p>'
            '<p class="override">Local <a href="/local-comment-source">comment source</a></p></div>'
        )
        (bodies / "feed").write_text("<rss><channel><item><link>/story</link></item></channel></rss>")
        (bodies / "sitemap").write_text(
            '<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">'
            '<url><loc>https://other.test/story</loc></url></urlset>'
        )
        outlets = {"desk.test": ("feed", "application/rss+xml"), "other.test": ("sitemap", "application/xml")}
        index = [
            {"url": f"https://{host}/{path}", "status": 200, "body": body, "headers": {"etag": '"held"', "content-type": mime}}
            for host, (discovery, content_type) in outlets.items()
            for path, body, mime in (
                ("robots.txt", "robots", "text/plain"), (discovery, discovery, content_type),
                ("story", "article", "text/html"),
            )
        ]
        (root / "index.jsonl").write_text("\n".join(map(json.dumps, index)))
        (root / "decisions.toml").write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "test.publisher"
sources = ["web_news"]
hosts = {json.dumps(list(outlets))}
decision = "collect"
robots = "obey"
''')
        header = '''schema = "ghimera.watch/2"
watch_id = "web"
title = "Outlets"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true
'''
        for name, selector, rules in (
            ("initial", ".old", 'min_body_chars = 1\nbody_redact = ["marker"]\nlanguage = "en"'
             '\npublished = [".published"]\ntimezone = "Asia/Tokyo"\nauthor_pattern = "By (?P<author>Desk Reporter)"'),
            ("correction", ".new", 'timezone = "Asia/Jakarta"\nauthor_pattern = "Credit (?P<author>Desk Wire)"'),
        ):
            recipe = header + f'[publisher_extraction_profiles.layout]\nbody = ["{selector}"]\n{rules}\n'
            recipe += '''[publisher_comment_profiles.layout]
row = ".comment"
id_attribute = "data-id"
body = ".message"
'''
            for host, (discovery, _) in outlets.items():
                recipe += f'''[[sites]]
site_id = "{host.split(".")[0]}"
hosts = ["{host}"]
seeds = [{{kind = "{discovery}", url = "https://{host}/{discovery}"}}]
'''
                if name == "initial" or host == "desk.test":
                    recipe += 'publisher_extraction_profile = "layout"\n'
                    recipe += 'publisher_comment_profile = "layout"\n'
                    if (name == "initial" and host == "other.test") or name == "correction":
                        recipe += '[sites.publisher_comments]\nbody = ".override"\n'
                if host == "other.test":
                    recipe += ('[sites.extraction]\nbody = [".local-story"]\ntimezone = "Asia/Manila"\n'
                               'published = []\npublished_pattern = \'(?<=Printed )[0-9T:.-]+\'\n'
                               'author_pattern = "Local byline (?P<author>Feature Reporter)"\n')
            (root / f"{name}.toml").write_text(recipe)

        def validators():
            with contextlib.closing(sqlite3.connect(root / "state/watch-state.sqlite3")) as db:
                return dict(db.execute("SELECT item_key, etag FROM items WHERE item_id IN (?,?)",
                                       [f"https://{host}/story" for host in outlets]))

        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--reload-decisions", "--allow-sources", "web_news"]
        with service(command, sock):
            assert request(sock, "capabilities")["publisher_extraction_refresh"]
            config = request(sock, "configurations", {"id": "web", "mode": "standing", "recipe": "initial"}, 201)
            watch = request(sock, "collections", {"configuration_id": "web", "revision": config["revision"],
                                                   "idempotency_key": "initial", "run_now": True}, 202)
            route = f"collections/{watch['id']}"

            def receipt(run_id):
                return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                  lambda row: "receipt" in row)["receipt"]

            mission_config = request(sock, "configurations", {
                "id": "private", "mode": "mission", "recipe": "initial", "max_requests": 20, "max_seconds": 90,
            }, 201)
            mission = request(sock, "collections", {
                "configuration_id": mission_config["id"], "revision": mission_config["revision"],
                "idempotency_key": "pin-initial-layout", "await_rounds": True, "defer_initial_run": True,
            }, 202)
            assert receipt(watch["active_run"])["feed"]["written"] == 4
            initial = validators()
            assert initial == {"desk:https://desk.test/story": '"held"', "other:https://other.test/story": '"held"'}
            proposal = {"recipe": "correction", "expected_revision": config["revision"], "apply_extraction": True}
            preview = request(sock, route + "/publisher-refresh-preview", proposal)
            assert preview["changed"] and validators() == initial
            updated = request(sock, route + "/publisher-refresh", {**proposal, "idempotency_key": "selectors",
                              "expected_spec_sha256": preview["spec_sha256"]}, 202)
            assert updated["revision"] != watch["revision"]
            assert validators() == {**initial, "desk:https://desk.test/story": ""}

        # An unconditional read cannot prove the corrected projection from a 304.
        (root / "index.jsonl").write_text("\n".join(json.dumps(
            dict(entry, status=304) if entry["url"] == "https://desk.test/story" else entry
        ) for entry in index))
        with service(command, sock):
            run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "unexpected-304"}, 202)
            refused = receipt(run["id"])
            assert refused["feed"]["written"] == 0
            assert any(entry["reason"] == "item_unavailable" for entry in refused["refusals"])
            assert validators() == {**initial, "desk:https://desk.test/story": ""}

        (root / "index.jsonl").write_text("\n".join(map(json.dumps, index)))
        with service(command, sock):
            assert request(sock, route)["revision"] == updated["revision"]
            run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "correction"}, 202)
            assert receipt(run["id"])["feed"]["written"] == 2
            assert validators() == initial
            run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "repeat"}, 202)
            assert receipt(run["id"])["feed"]["written"] == 0
            mission_route = f"collections/{mission['id']}"
            run = request(sock, mission_route + "/rounds", {"round_id": "pinned", "resume_recipe": True}, 202)
            finished = wait_until(lambda: request(sock, f"{mission_route}/runs/{run['id']}"),
                                  lambda row: "receipt" in row)
            assert finished["revision"] == mission_config["revision"]
            assert finished["receipt"]["feed"]["written"] == 4, finished

        rows = [json.loads(line) for batch in (root / "out").rglob("*.items.jsonl.gz")
                for line in gzip.decompress(batch.read_bytes()).splitlines()]
        latest, = (row for row in rows if row["version"] == 2 and row["item_id"] == "https://desk.test/story")
        outlet, = (row for row in rows if row["item_id"] == "https://other.test/story")
        assert outlet["version"] == 1 and outlet["watch"]["links"] == ["https://other.test/outlet-source"]
        assert len(rows) == 6
        assert "current layout with [redacted]" in latest["text"]
        assert latest["watch"]["links"] == ["https://desk.test/new-source"]
        assert latest["published_at"] == "2026-12-01T00:15:32.125000+07:00"
        assert outlet["published_at"] == "2026-12-01T00:15:32.125000+08:00"
        assert latest["author"]["name"] == "Desk Wire"
        assert outlet["author"]["name"] == "Feature Reporter"
        comments = [row for row in rows if row["provider_record"].get("publisher_comment_id") == "one"]
        desk = sorted((row for row in comments if row["thread"]["root_id"] == latest["item_id"]),
                      key=lambda row: row["version"])
        other, = (row for row in comments if row["thread"]["root_id"] == "https://other.test/story")
        assert [row["watch"]["links"] for row in desk] == [
            ["https://desk.test/shared-comment-source"], ["https://desk.test/local-comment-source"],
        ]
        assert desk[0]["item_id"] == desk[1]["item_id"] and desk[1]["version"] == 2
        assert other["watch"]["links"] == ["https://other.test/local-comment-source"] and other["version"] == 1

        private = [json.loads(line) for batch in (root / "state" / "missions" / mission["id"]).rglob("*.items.jsonl.gz")
                   for line in gzip.decompress(batch.read_bytes()).splitlines()]
        assert len(private) == 4 and all(row["version"] == 1 for row in private)
        private_desk, = (row for row in private if row["item_id"] == latest["item_id"])
        assert private_desk["published_at"] == "2026-12-01T00:15:32.125000+09:00"
        assert private_desk["author"]["name"] == "Desk Reporter"
        assert {row["item_id"]: row["watch"]["links"] for row in private} == {
            latest["item_id"]: ["https://desk.test/old-source"],
            outlet["item_id"]: ["https://other.test/outlet-source"],
            desk[0]["item_id"]: ["https://desk.test/shared-comment-source"],
            other["item_id"]: ["https://other.test/local-comment-source"],
        }


def test_publisher_inline_comments_resume_and_keep_a_private_mission(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        bodies = root / "bodies"
        bodies.mkdir()
        url = "https://paper.test/story"
        recipe = root / "paper.toml"
        recipe.write_text(f'''schema = "ghimera.watch/2"
watch_id = "paper"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true
[publisher_comment_profiles.newsroom]
row = ".comment"
id_attribute = "data-id"
body = "p"
parent_attribute = "data-parent"
author = ".author"
author_id_attribute = "data-user"
permalink = ".permalink"
published = "time"
[[sites]]
site_id = "paper"
hosts = ["paper.test"]
seeds = [{{kind = "item", url = "{url}"}}]
publisher_comment_profile = "newsroom"
[sites.extraction]
body = ["article"]
min_body_chars = 1
[sites.publisher_comments]
body = ".body"
items_per_run = 1
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher"
sources = ["web_news"]
hosts = ["paper.test"]
decision = "collect"
robots = "obey"
''')
        page = '''
<head><base href="/citations/old/"></head>
<article><h1>Independent article</h1><p>News <a href="/original">source</a></p>
  <div class="comment" data-id="one"><span class="author" data-user="reader-1">First reader</span>
    <time datetime="2026-12-03T12:00:00Z"></time>
    <a class="permalink" href="#one">Link</a>
    <section class="body">An observation <a href="/one-source">First citation</a>
      <div class="comment" data-id="two" data-parent="one"><span class="author" data-user="reader-2">Second reader</span>
        <a class="permalink" href="https://elsewhere.test/message">Link</a>
        <p class="body">A reply <a href="two-source#section">Second citation</a><a href="tel:123">Call</a></p>
      </div>
    </section>
  </div>
  <div class="comment" data-id="dupe"><p class="body">Ambiguous comment</p></div>
  <div class="comment" data-id="dupe"><p class="body">Another ambiguous comment</p></div>
</article>
'''
        missing_comments = '<article><h1>Independent article</h1><p>News <a href="/original">source</a></p></article>'
        (bodies / "story").write_text(page)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (root / "index.jsonl").write_text("\n".join(map(json.dumps, [
            {"url": "https://paper.test/robots.txt", "status": 200, "body": "robots", "headers": {"content-type": "text/plain"}},
            {"url": url, "status": 200, "body": "story", "headers": {"content-type": "text/html", "etag": '"page"'}},
        ])))
        state = root / "state"
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news"]
        snapshot = root / "original.json"
        snapshot.write_text(json.dumps({
            "schema": "ghimera.external-collector-state/1", "day": datetime.now(timezone.utc).date().isoformat(),
            "written_today": 0, "cursor": {"seen": {}, "frontiers": {}},
        }))
        subprocess.run([binary, "import-publisher-state", "--state", str(state), str(snapshot), str(recipe)],
                       check=True, capture_output=True, timeout=10)

        def receipt(route, run_id):
            return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"), lambda row: "receipt" in row)["receipt"]

        def rows(directory):
            return [json.loads(line) for batch in directory.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(batch.read_bytes()).splitlines()]

        def held_validator():
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                return db.execute("SELECT etag FROM items WHERE watch_id='paper' AND item_id=?", (url,)).fetchone()[0]

        with service(command, sock):
            assert request(sock, "capabilities")["publisher_html_comments"]
            assert request(sock, "capabilities")["publisher_comment_profiles"]
            config = request(sock, "configurations", {"id": "standing", "mode": "standing", "recipe": "paper"}, 201)
            standing = request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                       "idempotency_key": "start", "run_now": True}, 202)
            route = f"collections/{standing['id']}"
            assert receipt(route, standing["active_run"])["feed"]["written"] == 2
            assert held_validator() == ""

        with service(command, sock):
            def run_standing(label):
                run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
                return receipt(route, run["id"])

            (bodies / "story").write_text(missing_comments)
            interrupted = run_standing("temporarily-empty")
            assert interrupted["feed"]["written"] == 0
            assert held_validator() == ""
            assert any(row["reason"] == "publisher_comment_page_unavailable" for row in interrupted["refusals"])

        with service(command, sock):
            (bodies / "story").write_text(page.replace("An observation", "An edited observation"))
            assert run_standing("resume")["feed"]["written"] == 1 and held_validator() == ""
            assert any(row.get("thread", {}).get("post_kind") == "reply" for row in rows(root / "out"))
            (bodies / "story").write_text(page.replace("/citations/old/", "/citations/corrected/"))
            assert run_standing("edit")["feed"]["written"] == 1 and held_validator() == '"page"'
            assert run_standing("duplicate")["feed"]["written"] == 0
            config = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "paper",
                                                       "max_requests": 12, "max_seconds": 60}, 201)
            mission = request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                    "idempotency_key": "mission", "await_rounds": True}, 202)
            mission_route = f"collections/{mission['id']}"
            assert receipt(mission_route, mission["active_run"])["feed"]["written"] == 2

        with service(command, sock):
            (bodies / "story").write_text(missing_comments)
            still_pending = request(sock, mission_route + "/rounds",
                                    {"round_id": "temporarily-empty", "resume_recipe": True}, 202)
            interrupted = receipt(mission_route, still_pending["id"])
            assert interrupted["feed"]["written"] == 0
            assert any(row["reason"] == "publisher_comment_page_unavailable" for row in interrupted["refusals"])

        with service(command, sock):
            (bodies / "story").write_text(page.replace("/citations/old/", "/citations/corrected/"))
            follow = request(sock, mission_route + "/rounds", {"round_id": "finish", "resume_recipe": True}, 202)
            resumed = receipt(mission_route, follow["id"])
            assert resumed["feed"]["written"] == 1, resumed

        observed = rows(root / "out")
        article, = (row for row in observed if row["item_id"] == url)
        parent, = (row for row in observed if row["provider_record"].get("publisher_comment_id") == "one")
        reply, edited = sorted((row for row in observed if row.get("thread", {}).get("post_kind") == "reply"),
                               key=lambda row: row["version"])
        assert len(observed) == 4 and article["watch"]["links"] == ["https://paper.test/original"]
        assert "An observation" not in article["text"] and "A reply" not in parent["text"]
        assert parent["url"] == url + "#one" and parent["watch"]["links"] == ["https://paper.test/one-source"]
        assert parent["author"] == {"id": "reader-1", "name": "First reader", "scope": "paper.test"}
        assert reply["url"] == url and reply["thread"] == edited["thread"]
        assert reply["thread"]["parent_id"] == parent["item_id"] and reply["thread"]["root_id"] == url
        assert reply["item_id"] == edited["item_id"] and edited["version"] == 2
        assert reply["text"] == edited["text"] and "Call" in edited["text"]
        assert reply["watch"]["links"] == ["https://paper.test/citations/old/two-source#section"]
        assert edited["watch"]["links"] == ["https://paper.test/citations/corrected/two-source#section"]
        private = rows(state / "missions" / mission["id"])
        assert len(private) == 3
        assert {row["item_id"] for row in private} == {article["item_id"], parent["item_id"], reply["item_id"]}
        assert all(row["version"] == 1 for row in private)
        mission_reply, = (row for row in private if row["item_id"] == reply["item_id"])
        assert mission_reply["thread"] == reply["thread"]
        assert mission_reply["watch"]["links"] == edited["watch"]["links"]
        rollback = root / "rollback.json"
        subprocess.run([binary, "export-publisher-state", "--state", str(state), "--out", str(rollback),
                        str(snapshot), str(recipe)], check=True, capture_output=True, timeout=10)
        exported = json.loads(rollback.read_text())
        assert set(exported["cursor"]["seen"]) == {url} and exported["written_today"] == 4


def test_publisher_comment_pagination_shares_the_budget_and_resumes(binary, replace_entry=False, rendered_barrier=False):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        bodies = root / "bodies"
        bodies.mkdir()
        article = "https://paper.test/story"
        (root / "paper.toml").write_text(r'''schema = "ghimera.watch/2"
watch_id = "paper"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[publisher_limits]
max_discovery_requests = 1
max_articles = 1
[[sites]]
site_id = "paper"
hosts = ["paper.test"]
seeds = [{kind = "item", url = "https://paper.test/story"}]
[sites.extraction]
body = ["article"]
min_body_chars = 1
[sites.publisher_comments]
row = ".comment"
id_attribute = "data-id"
body = ".body"
parent_attribute = "data-parent"
author = ".author"
author_id_attribute = "data-user"
permalink = ".permalink"
items_per_run = 1
next = "a.next"
page_pattern = '\Ahttps://paper\.test/comments\?page=[2345]\z'
pages_per_run = 1
''')
        if rendered_barrier:
            paper = root / "paper.toml"
            paper.write_text(paper.read_text().replace("[sites.extraction]", "render_html = true\n[sites.extraction]"))
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher"
sources = ["web_news"]
hosts = ["paper.test"]
decision = "collect"
robots = "obey"
''')
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")

        def comment(ident, parent="", permalink=""):
            return f'''<div class="comment" data-id="{ident}" data-parent="{parent}">
<span class="author" data-user="user-{ident}">Reader {ident}</span>
<p class="body">Comment {ident} <a href="/reference/{ident}">citation</a></p>
<a class="permalink" href="{permalink}">permalink</a></div>'''

        def next_page(number):
            return f'<a class="next" href="/comments?page={number}">Next</a>'

        story = f"<article><h1>News</h1><p>Independent article</p>{comment('one', permalink='#one')}</article>"
        (bodies / "story").write_text(story + next_page(2))
        (bodies / "page2").write_text(comment("one", permalink="#copy") + comment("two", "one", "#two") +
                                     comment("three", "two") + next_page(3))
        (bodies / "page3").write_text(comment("two", "one", "#copy-two") + comment("four", "three") + next_page(2) +
                                     '<a class="next" href="https://another.test/comments?page=4">Outside</a>')
        (bodies / "page5").write_text(comment("five", "four", "#five"))
        (bodies / "empty").write_bytes(b"")

        def index(status, closed_page3=False):
            if rendered_barrier and status == 304:
                # Browser reads are unconditional, even when the original HTML is unchanged.
                status = 200
            entries = [
                {"url": "https://paper.test/robots.txt", "status": 200, "body": "robots",
                 "headers": {"content-type": "text/plain"}},
                {"url": article, "status": status, "body": "story", "headers": {"content-type": "text/html", "etag": '"story"'}},
                {"url": "https://paper.test/comments?page=4", "status": 302, "body": "empty", "headers": {"location": "/private"}},
                *({"url": f"https://paper.test/comments?page={number}",
                   "status": 410 if number == 3 and closed_page3 else 200, "body": f"page{number}",
                   "headers": {"content-type": "text/html"}} for number in (2, 3, 5)),
            ]
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, entries)))

        index(200)
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news"]
        if rendered_barrier:
            command.extend(["--worker", f"{sys.executable} {write_render_replay_worker(root)}"])

        def receipt(route, run_id):
            value = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"), lambda row: "receipt" in row)["receipt"]
            assert value["publisher_budget"]["article_requests"] == 1, value
            return value

        def new_standing_run(route, label):
            run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
            return receipt(route, run["id"])

        def start(mode, label):
            bounds = {"max_requests": 30, "max_seconds": 90} if mode == "mission" else {}
            config = request(sock, "configurations", {"id": label, "mode": mode, "recipe": "paper", **bounds}, 201)
            actions = {"await_rounds": True} if mode == "mission" else {"run_now": True}
            collection = request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                       "idempotency_key": label, **actions}, 202)
            return f"collections/{collection['id']}", collection

        def rows(directory):
            return [json.loads(line) for batch in directory.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(batch.read_bytes()).splitlines()]

        def interrupt_page_two(run):
            page_two = bodies / "page2"
            original = page_two.read_text()
            overrides = root / "render-overrides.json"
            if rendered_barrier:
                interstitial = ('<title>Verify you are human</title>'
                                + comment("two", "one", "#two") + comment("bogus", "two"))
                overrides.write_text(json.dumps({"https://paper.test/comments?page=2": interstitial}))
            else:
                page_two.write_text("<p>Comments temporarily unavailable</p>" + next_page(3))
            try:
                interrupted = run()
            finally:
                if rendered_barrier:
                    overrides.unlink()
                else:
                    page_two.write_text(original)
            assert interrupted["feed"]["written"] == 0, interrupted
            expected_reason = "blocked" if rendered_barrier else "publisher_comment_page_unavailable"
            assert any(row["reason"] == expected_reason for row in interrupted["refusals"])
            with contextlib.closing(sqlite3.connect(root / "state/watch-state.sqlite3")) as db, db:
                scope, progress, due = db.execute(
                    "SELECT scope,progress,due FROM native_publisher_comment_pages WHERE due > 0"
                ).fetchone()
                assert json.loads(progress)["next"] == "https://paper.test/comments?page=2"
                assert due > time.time()
                # Make the scheduled retry eligible without a wall-clock delay in this replay.
                db.execute("UPDATE native_publisher_comment_pages SET due = 0 WHERE scope = ?", (scope,))
                if rendered_barrier:
                    cooled = db.execute("UPDATE hosts SET cooldown_until = 0 WHERE host = ? AND blocked_reason = ?",
                                        ("paper.test", "challenge_not_solved"))
                    assert cooled.rowcount == 1

        with service(command, sock):
            assert request(sock, "capabilities")["publisher_comment_pagination"]
            route, collection = start("standing", "watch")
            assert receipt(route, collection["active_run"])["feed"]["written"] == 2
        index(304)
        with service(command, sock):
            first_page = new_standing_run(route, "page2-first")
            assert first_page["feed"]["written"] == 1, first_page
            with contextlib.closing(sqlite3.connect(root / "state/watch-state.sqlite3")) as db:
                spent = dict(db.execute(
                    "SELECT kind,value FROM native_control WHERE id='paper' AND kind IN "
                    "('publisher_comment_items:paper','publisher_comment_pages:paper')"
                ))
            assert len(spent) == 2
            assert all(json.loads(value) == {"run_id": first_page["run_id"], "used": 1} for value in spent.values())
        if replace_entry:
            (bodies / "story").write_text(story + next_page(5))
            index(200)
        with service(command, sock):
            assert new_standing_run(route, "article-turn-1")["feed"]["written"] == 0
        if replace_entry:
            with contextlib.closing(sqlite3.connect(root / "state/watch-state.sqlite3")) as db:
                progress, = db.execute("SELECT progress FROM native_publisher_comment_pages").fetchone()
            assert json.loads(progress)["next"] == "https://paper.test/comments?page=2", progress
            index(304)
        else:
            with service(command, sock):
                interrupt_page_two(lambda: new_standing_run(route, "page2-temporarily-empty"))
                assert new_standing_run(route, "article-after-empty")["feed"]["written"] == 0
        with service(command, sock):
            assert new_standing_run(route, "page2-rest")["feed"]["written"] == 1
            assert new_standing_run(route, "article-turn-2")["feed"]["written"] == 0
            completed = new_standing_run(route, "page3")
            assert completed["feed"]["written"] == 1, completed
            assert {entry["reason"] for entry in completed["refusals"]} == {
                "publisher_comment_next_out_of_scope", "publisher_comment_pagination_cycle",
            }
            if replace_entry:
                assert new_standing_run(route, "article-turn-3")["feed"]["written"] == 0
                assert new_standing_run(route, "new-thread-entry")["feed"]["written"] == 1

        observed = rows(root / "out")
        _, = (row for row in observed if row["item_id"] == article)
        comments = {row["provider_record"]["publisher_comment_id"]: row for row in observed if "thread" in row}
        expected = {"one", "two", "three", "four"} | ({"five"} if replace_entry else set())
        assert len(observed) == len(expected) + 1 and set(comments) == expected
        pairs = [("two", "one"), ("three", "two"), ("four", "three")]
        if replace_entry:
            pairs.append(("five", "four"))
            assert comments["five"]["provider_record"]["http"]["final_url"] == "https://paper.test/comments?page=5"
        for child, parent in pairs:
            assert comments[child]["thread"]["parent_id"] == comments[parent]["item_id"]
            assert comments[child]["thread"]["root_id"] == article
            assert comments[child]["watch"]["links"] == [f"https://paper.test/reference/{child}"]
        assert comments["one"]["url"] == article + "#one"
        assert comments["two"]["url"] == "https://paper.test/comments?page=2#two"
        assert comments["four"]["provider_record"]["http"]["final_url"] == "https://paper.test/comments?page=3"

        (bodies / "story").write_text(story + next_page(2))
        if replace_entry:
            (bodies / "page5").write_text(comment("four", "three") + comment("five", "four", "#five"))
        index(200, closed_page3=replace_entry)
        with service(command, sock):
            mission_route, mission = start("mission", "mission")
            assert receipt(mission_route, mission["active_run"])["feed"]["written"] == 2

            def mission_round(label):
                run = request(sock, mission_route + "/rounds", {"round_id": label, "resume_recipe": True}, 202)
                return receipt(mission_route, run["id"])

            rounds = [("page2-first", 1), ("article-turn-1", 0), ("page2-rest", 1), ("article-turn-2", 0)]
            if replace_entry:
                rounds.extend([("page3-retired", 0), ("article-turn-3", 0), ("new-thread-entry", 1),
                               ("article-turn-4", 0), ("new-thread-rest", 1)])
            else:
                rounds.append(("page3", 1))
            for label, count in rounds:
                if replace_entry and label == "article-turn-1":
                    (bodies / "story").write_text(story + next_page(5))
                if not replace_entry and label == "page2-rest":
                    interrupt_page_two(lambda: mission_round("page2-temporarily-empty"))
                    assert mission_round("article-after-empty")["feed"]["written"] == 0
                result = mission_round(label)
                assert result["feed"]["written"] == count, result
                if label == "page3-retired":
                    assert any(row["reason"] == "publisher_comment_page_unavailable" and row["detail"] == "HTTP 410"
                               for row in result["refusals"]), result

        assert rows(root / "out") == observed
        private = rows(root / "state" / "missions" / mission["id"])
        assert len(private) == len(observed) and {item["item_id"] for item in private} == {item["item_id"] for item in observed}
        if replace_entry:
            last, = (row for row in private if row["item_id"] == comments["five"]["item_id"])
            assert last["thread"] == comments["five"]["thread"]

        (bodies / "story").write_text(story + next_page(4))
        with service(command, sock):
            redirect_route, redirect = start("mission", "redirect")
            assert receipt(redirect_route, redirect["active_run"])["feed"]["written"] == 2
            follow = request(sock, redirect_route + "/rounds", {"round_id": "scope", "resume_recipe": True}, 202)
            guard = receipt(redirect_route, follow["id"])
            assert guard["feed"]["written"] == 0
            refused, = guard["refusals"]
            assert refused["reason"] == "redirect_out_of_scope"
            assert guard["hosts"][0]["requests"] == 1


def test_publisher_replacement_thread_progresses_while_the_old_page_retries(binary):
    for mode in ("standing", "mission"):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, out = root / "c.sock", root / "state", root / "out"
            bodies = root / "bodies"
            bodies.mkdir()
            host = "https://paper.test"
            article, old, new = (host + suffix for suffix in ("/story", "/comments/old", "/comments/new"))
            (root / "paper.toml").write_text(r'''schema = "ghimera.watch/2"
watch_id = "paper"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true
[pace]
max_retries = 0
[publisher_limits]
max_discovery_requests = 1
max_articles = 1
[[sites]]
site_id = "paper"
hosts = ["paper.test"]
seeds = [{kind = "item", url = "https://paper.test/story"}]
[sites.extraction]
body = ["article"]
min_body_chars = 1
[sites.publisher_comments]
row = ".comment"
id_attribute = "data-id"
parent_attribute = "data-parent"
author = ".author"
author_id_attribute = "data-user"
body = "p"
next = "a.next"
page_pattern = '\Ahttps://paper\.test/comments/(?:old|new)\z'
items_per_run = 1
pages_per_run = 1
''')
            (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher"
sources = ["web_news"]
hosts = ["paper.test"]
decision = "collect"
robots = "obey"
''')

            def comment(ident, text, parent=""):
                return (f'<div class="comment" data-id="{ident}" data-parent="{parent}">'
                        f'<span class="author" data-user="reader-{ident}">Reader {ident}</span><p>{text}</p></div>')

            def replay(entry, article_status=304, old_status=200):
                story = f"<article><h1>News</h1><p>Independent article</p>{comment('one', 'First')}</article>"
                responses = [
                    (host + "/robots.txt", 200, "robots", "text/plain", "User-agent: *\nAllow: /\n"),
                    (article, article_status, "story", "text/html", story + f'<a class="next" href="{entry}">More</a>'),
                    (old, old_status, "old", "text/html", comment("two", "Old text", "one") +
                     comment("three", 'Late <a href="/ref#source">citation</a>', "two")),
                    (new, 200, "new", "text/html", comment("two", "Current text", "one") +
                     comment("four", "Replacement reply", "three")),
                ]
                index = []
                for url, status, name, media, body in responses:
                    (bodies / name).write_text(body)
                    index.append({"url": url, "status": status, "body": name, "headers": {"content-type": media, "etag": '"fixture"'}})
                (root / "index.jsonl").write_text("\n".join(map(json.dumps, index)))

            def rows(directory):
                return [json.loads(line) for path in directory.rglob("*.items.jsonl.gz")
                        for line in gzip.decompress(path.read_bytes()).splitlines()]

            command = [binary, "api", "--socket", str(sock), "--state", str(state), "--out", str(out),
                       "--specs", str(root), "--decisions", str(root / "decisions.toml"), "--replay", str(root),
                       "--allow-sources", "web_news"]

            def run_round(label, written):
                with service(command, sock):
                    if mode == "standing":
                        action = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
                    else:
                        action = request(sock, route + "/rounds", {"round_id": label, "resume_recipe": True}, 202)
                    return settled(action["id"], written)

            def settled(run_id, written):
                receipt = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                     lambda result: "receipt" in result)["receipt"]
                assert receipt["feed"]["written"] == written, receipt
                assert receipt["publisher_budget"]["article_requests"] == 1, receipt
                return receipt

            replay(old, 200)
            with service(command, sock):
                limits = {"max_requests": 36, "max_seconds": 180} if mode == "mission" else {}
                collect_options = {"await_rounds": True} if mode == "mission" else {"run_now": True}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "paper", **limits}, 201)
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                           "idempotency_key": mode, **collect_options}, 202)
                route = f"collections/{collection['id']}"
                settled(collection["active_run"], 2)

            replay(old)
            run_round("old-page-part", 1)
            replay(new, 200, 502)
            run_round("advertise-replacement", 0)
            replay(new, 304, 502)
            failed = run_round("old-page-unavailable", 0)
            assert failed["sites"].get("paper", {}).get("publisher_comment_scan_retained") == 1, failed

            run_round("article-turn", 0)
            run_round("new-page-part", 1)
            run_round("article-turn-2", 0)
            run_round("new-page-rest", 1)
            directory = out if mode == "standing" else state / "missions" / collection["id"]
            by_comment = {row["provider_record"].get("publisher_comment_id") for row in rows(directory)}
            assert "three" not in by_comment and "four" in by_comment
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db, db:
                due, saved = db.execute("SELECT due,progress FROM native_publisher_comment_retained").fetchone()
                assert due > 0 and json.loads(saved)["next"] == old
                offset, = db.execute("SELECT value FROM native_control WHERE kind LIKE 'publisher_comment_retained_cursor:%'").fetchone()
                assert offset == "two"
                db.execute("UPDATE native_publisher_comment_retained SET due=0")

            replay(new)
            run_round("article-turn-3", 0)
            run_round("old-page-recovered", 1)
            observed = rows(directory)
            edits = sorted((row for row in observed if row["provider_record"].get("publisher_comment_id") == "two"),
                           key=lambda row: row["version"])
            assert [(row["version"], row["text"]) for row in edits] == [(1, "Old text"), (2, "Current text")]
            assert edits[0]["author"] == edits[1]["author"] == {
                "id": "reader-two", "name": "Reader two", "scope": "paper.test",
            }
            three, = (row for row in observed if row["provider_record"].get("publisher_comment_id") == "three")
            four, = (row for row in observed if row["provider_record"].get("publisher_comment_id") == "four")
            assert four["thread"]["parent_id"] == three["item_id"] and three["thread"]["parent_id"] == edits[0]["item_id"]
            assert three["watch"]["links"] == [host + "/ref#source"] and three["thread"]["root_id"] == article
            assert three["provider_record"]["http"]["final_url"] == old
            assert len(observed) == 6
            if mode == "mission":
                assert rows(out) == []
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                assert db.execute("SELECT count(*) FROM native_publisher_comment_retained").fetchone() == (0,)
                assert db.execute("SELECT count(*) FROM native_control WHERE kind LIKE 'publisher_comment_retained_cursor:%'").fetchone() == (0,)


def test_publisher_json_comments_resume_an_admitted_cursor(binary, preview=False):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        bodies = root / "bodies"
        bodies.mkdir()
        article = "https://paper.test/story"
        first_page = "https://comments.paper.test/v1/thread?story=7&cursor=initial"
        second_page = "https://comments.paper.test/v1/thread?story=7&cursor=A%2B%2F%26%3D"
        recipe = root / "paper.toml"
        spec = r'''schema = "ghimera.watch/2"
watch_id = "paper"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[publisher_limits]
max_discovery_requests = 1
max_articles = 1
[publisher_comment_profiles.widget.json]
rows = "result.posts"
id = "id"
body = "content.text"
parent = "parent"
author_id = "author.id"
author_name = "author.name"
published = "time"
permalink = "link"
links = "content.references"
inline_replies = "children"
next = "result.after"
cursor_parameter = "cursor"
format = "jsonp"
body_format = "html"
[[sites]]
site_id = "paper"
hosts = ["paper.test"]
terms_decision = "publication"
seeds = [{kind = "item", url = "https://paper.test/story"}]
publisher_comment_profile = "widget"
[sites.extraction]
body = ["article"]
min_body_chars = 1
body_redact = ["secret-marker"]
[sites.publisher_comments]
next = "section[data-comments]"
next_attribute = "data-comments"
page_pattern = '\Ahttps://comments\.paper\.test/v1/thread\?'
items_per_run = 1
pages_per_run = 1
[sites.publisher_comments.json]
body = "content.html"
host = "comments.paper.test"
terms_decision = "public-comments"
'''
        if preview:
            spec = spec.replace("[sites.publisher_comments.json]", 'row = ".comment"\nid_attribute = "data-id"\n'
                                'body = "p"\n[sites.publisher_comments.json]')
        recipe.write_text(spec)
        inline = '<div class="comment" data-id="81"><p>An older preview.</p></div>' if preview else ''
        (bodies / "story").write_text(f'<article><h1>Article</h1><p>Publisher reporting</p>{inline}</article>'
                                     f'<section data-comments="{first_page.replace("&", "&amp;")}"></section>')
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        opener = {
            "id": 81, "author": {"id": 91, "name": "Reader one"}, "time": "2026-12-05T00:00:00Z", "link": "#one",
            "content": {"html": '<p>First secret-marker <a href="/source?edition=2#summary">reference</a>'
                                '<a href="/source?edition=2#appendix">appendix</a>'
                                '<script>wrong text</script></p>',
                        "references": ["/source?edition=2#summary", "https://reference.test/original", "tel:123"]},
            "children": [{"id": 82, "author": {"id": 92, "name": "Reader two"}, "link": "#two",
                          "content": {"html": "Reply under the provider’s parent row."}}],
        }
        (bodies / "first").write_text(json.dumps({"result": {"posts": [opener], "after": "A+/&="}}))
        third = {"id": 83, "parent": 82, "author": {"id": 93}, "content": {"html": "A later reply."}}
        (bodies / "second").write_text("widget.page(" + json.dumps({"result": {"posts": [third], "after": None}}) + ");")

        def index(status):
            responses = [
                (article, status, "story", "text/html"),
                (first_page, 200, "first", "application/vnd.publisher+json"),
                (second_page, 200, "second", "application/javascript"),
                *((f"https://{host}/robots.txt", 200, "robots", "text/plain")
                  for host in ("paper.test", "comments.paper.test")),
            ]
            (root / "index.jsonl").write_text("\n".join(json.dumps({
                "url": url, "status": code, "body": name, "headers": {"content-type": media, "etag": '"fixture"'},
            }) for url, code, name, media in responses))

        index(200)
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publication"
sources = ["web_news"]
hosts = ["paper.test"]
decision = "collect"
robots = "obey"
''')
        preflight = [binary, "preflight", "--decisions", str(decisions), "--allow-sources", "web_news", str(recipe)]
        denied = subprocess.run(preflight, capture_output=True, text=True, timeout=12)
        assert denied.returncode == 1 and json.loads(denied.stdout)["recipes"][0]["seed_refusals"][0]["target"] == "publisher_comments"
        with decisions.open("a") as stream:
            stream.write('''[[decision]]
id = "public-comments"
sources = ["web_news"]
hosts = ["comments.paper.test"]
decision = "collect"
robots = "obey"
''')
        subprocess.run(preflight, capture_output=True, text=True, check=True, timeout=12)
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(root / "state"),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(decisions),
                   "--allow-sources", "web_news"]

        def settled(route, run_id):
            result = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                lambda row: "receipt" in row)["receipt"]
            assert result["publisher_budget"]["article_requests"] == 1 and not result["refusals"], result
            assert not result["worker_calls"]
            return result["feed"]["written"]

        def start(mode):
            bounds = {"max_requests": 30, "max_seconds": 90} if mode == "mission" else {}
            config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "paper", **bounds}, 201)
            action = {"await_rounds": True} if mode == "mission" else {"run_now": True}
            state = request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                   "idempotency_key": mode, **action}, 202)
            route = f"collections/{state['id']}"
            assert settled(route, state["active_run"]) == (2 if preview else 1)
            return state["id"], route

        def rows(directory):
            return [json.loads(line) for batch in directory.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(batch.read_bytes()).splitlines()]

        with service(command, sock):
            assert request(sock, "capabilities")["publisher_json_comments"]
            _, standing = start("standing")
        index(200 if preview else 304)
        stages = (("first", 1), ("article-turn1", 0), ("first-resumed", 1), ("article-turn2", 0), ("second", 1))
        for stage, count in stages:
            with service(command, sock):
                run = request(sock, standing + "/actions", {"action": "run_now", "idempotency_key": stage}, 202)
                assert settled(standing, run["id"]) == count
        public = rows(root / "out")
        by_id = {row["provider_record"].get("publisher_comment_id"): row for row in sorted(public, key=lambda row: row["version"])}
        assert len(public) == (5 if preview else 4) and set(by_id) == {None, "81", "82", "83"}
        first, reply, later = (by_id[ident] for ident in ("81", "82", "83"))
        assert first["version"] == (2 if preview else 1)
        assert first["author"] == {"id": "91", "name": "Reader one", "scope": "paper.test"}
        assert first["watch"]["extraction"] == "publisher_comment_json" and first["url"] == article + "#one"
        assert "First [redacted]" in first["text"] and "wrong text" not in first["text"]
        expected_links = ["https://paper.test/source?edition=2#summary", "https://paper.test/source?edition=2#appendix",
                          "https://reference.test/original"]
        assert first["watch"]["links"] == expected_links, first["watch"]["links"]
        assert reply["thread"]["parent_id"] == first["item_id"] and reply["thread"]["root_id"] == article
        assert later["thread"]["parent_id"] == reply["item_id"] and later["thread"]["root_id"] == article
        assert later["provider_record"]["http"]["final_url"] == second_page
        assert later["provenance"]["terms_decision_id"] == "public-comments"

        index(200)
        with service(command, sock):
            mission_id, mission = start("mission")
            for stage, count in stages:
                run = request(sock, mission + "/rounds", {"round_id": stage, "resume_recipe": True}, 202)
                assert settled(mission, run["id"]) == count
        private = rows(root / "state" / "missions" / mission_id)
        assert {row["item_id"] for row in private} == {row["item_id"] for row in public} and len(private) == len(public)
        private_first = max((row for row in private if row["item_id"] == first["item_id"]), key=lambda row: row["version"])
        assert private_first["watch"]["links"] == expected_links
        assert rows(root / "out") == public


def test_standing_publisher_comments_revisit_an_unchanged_article(binary, rotate_entry=False, permalink_edit=False,
                                                                 section_edit=False):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "c.sock"
        bodies = root / "bodies"
        bodies.mkdir()
        article = "https://paper.test/story"
        comments_url = "https://comments.paper.test/thread"
        replacement_url = "https://comments.paper.test/new-thread"
        (root / "paper.toml").write_text(r'''schema = "ghimera.watch/2"
watch_id = "paper"
title = "Synthetic publisher"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[publisher_limits]
max_discovery_requests = 1
max_articles = 1
[[sites]]
site_id = "paper"
hosts = ["paper.test"]
seeds = [{kind = "item", url = "https://paper.test/story"}]
[sites.extraction]
body = ["article"]
min_body_chars = 1
[sites.publisher_comments]
next = "a.comments"
page_pattern = '\Ahttps://comments\.paper\.test/(?:new-)?thread\z'
revisit_after_seconds = [10, 11, 3600]
[sites.publisher_comments.json]
host = "comments.paper.test"
rows = "comments"
id = "id"
body = "text"
parent = "parent"
author_id = "author"
links = "links"
permalink = "permalink"
''')

        if section_edit:
            with (root / "paper.toml").open("a") as recipe:
                recipe.write('body_format = "html"\n')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "publisher"
sources = ["web_news"]
hosts = ["paper.test", "comments.paper.test"]
decision = "collect"
robots = "obey"
''')
        def write_article(entry):
            (bodies / "story").write_text('<article><h1>Article</h1><p>Independent reporting</p></article>'
                                         f'<a class="comments" href="{entry}">Comments</a>')

        write_article(comments_url)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        first = {"id": 1, "text": "Original comment", "author": "reader-1", "links": ["https://paper.test/first"]}
        if permalink_edit:
            first["permalink"] = comments_url + "#original"
        citation = "https://reference.test/decision?edition=2"
        if section_edit:
            first["text"] = f'<p>Original comment <a href="{citation}#summary">citation</a></p>'
        reply = {"id": 2, "parent": 1, "text": "A new reply", "author": "reader-2", "links": ["https://paper.test/reply"]}
        (bodies / "comments").write_text(json.dumps({"comments": [first]}))

        def index(article_status, updated=False):
            responses = [
                (article, article_status, "story", "text/html"),
                (comments_url, 410 if updated else 200, "comments", "application/json"),
                (replacement_url, 200, "comments", "application/json"),
                *((f"https://{host}/robots.txt", 200, "robots", "text/plain")
                  for host in ("paper.test", "comments.paper.test")),
            ]
            (root / "index.jsonl").write_text("\n".join(json.dumps({
                "url": url, "status": code, "body": name, "headers": {"content-type": media, "etag": '"fixture"'},
            }) for url, code, name, media in responses))

        index(200)
        state = root / "state"
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(root / "out"), "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--allow-sources", "web_news"]

        def settled(route, run_id):
            result = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                lambda row: "receipt" in row)["receipt"]
            assert result["publisher_budget"]["article_requests"] == 1 and not result["refusals"], result
            return result

        def start(mode):
            bounds = {"max_requests": 20, "max_seconds": 90} if mode == "mission" else {}
            config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "paper", **bounds}, 201)
            action = {"await_rounds": True} if mode == "mission" else {"run_now": True}
            collection = request(sock, "collections", {"configuration_id": config["id"], "revision": config["revision"],
                                                       "idempotency_key": mode, **action}, 202)
            route = f"collections/{collection['id']}"
            assert settled(route, collection["active_run"])["feed"]["written"] == 1
            return collection["id"], route

        def standing_run(label):
            run = request(sock, standing + "/actions", {"action": "run_now", "idempotency_key": label}, 202)
            return settled(standing, run["id"])

        def jobs():
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                return db.execute("SELECT scope,due,progress FROM native_publisher_comment_pages").fetchall()

        with service(command, sock):
            assert request(sock, "capabilities")["publisher_comment_revisits"]
            _, standing = start("standing")
            initial = standing_run("first-comment-scan")
            assert initial["feed"]["written"] == 1
            assert initial["sites"]["paper"]["publisher_comment_revisit_scheduled"] == 1
        (_, due, progress), = jobs()
        started_at = json.loads(progress)["started_at"]
        assert due == started_at + 10
        entry = replacement_url if rotate_entry else comments_url
        if rotate_entry:
            write_article(entry)
        index(200 if rotate_entry else 304, updated=rotate_entry)
        update = {"permalink": entry + "#corrected"} if permalink_edit else {"links": ["https://paper.test/edited"]}
        if section_edit:
            update = {"text": first["text"].replace("#summary", "#evidence")}
        (bodies / "comments").write_text(json.dumps({"comments": [{**first, **update}, reply]}))
        with service(command, sock):
            article_turn = standing_run("article-read")
            assert article_turn["hosts"][0]["last_status"] == (200 if rotate_entry else 304)
            assert article_turn["feed"]["written"] == 0
            if rotate_entry:
                (_, updated_due, updated_progress), = jobs()
                assert json.loads(updated_progress)["next"] == entry
                assert json.loads(updated_progress)["started_at"] == started_at
                assert updated_due < started_at + 3600
            wait_until(time.time, lambda now: now >= started_at + 11, timeout=20)
            revisit = standing_run("scheduled-comment-scan")
            assert revisit["feed"]["written"] == 2, revisit
            assert {host["host"] for host in revisit["hosts"]} == {"comments.paper.test"}
            (scope, next_due, next_progress), = jobs()
            assert scope == "paper:paper" and next_due == started_at + 3600
            assert json.loads(next_progress)["next"] == entry

        def rows(base):
            return [json.loads(line) for batch in base.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(batch.read_bytes()).splitlines()]

        public = rows(root / "out")
        assert len(public) == 4
        original, revised = sorted((row for row in public if row["provider_record"].get("publisher_comment_id") == "1"),
                                   key=lambda row: row["version"])
        linked, = (row for row in public if row["provider_record"].get("publisher_comment_id") == "2")
        assert revised["version"] == 2 and original["item_id"] == revised["item_id"]
        expected_links = [citation + "#evidence", *first["links"]] if section_edit else update.get("links", first["links"])
        assert revised["watch"]["links"] == expected_links
        if permalink_edit:
            assert original["url"] == first["permalink"]
            assert revised["url"] == update["permalink"]
            assert revised["text"] == original["text"] and revised["author"] == original["author"]
        if section_edit:
            assert original["watch"]["links"] == [citation + "#summary", *first["links"]]
            assert revised["text"] == original["text"] and revised["author"] == original["author"]
            assert revised["watch"]["body_sha256"] != original["watch"]["body_sha256"]
        assert revised["provider_record"]["http"]["final_url"] == entry
        assert linked["thread"]["parent_id"] == revised["item_id"] and linked["thread"]["root_id"] == article
        index(200, updated=rotate_entry)
        with service(command, sock):
            mission_id, mission = start("mission")
            scan = request(sock, mission + "/rounds", {"round_id": "comments", "resume_recipe": True}, 202)
            assert settled(mission, scan["id"])["feed"]["written"] == 2
        assert jobs() == [(scope, next_due, next_progress)]
        private = rows(state / "missions" / mission_id)
        assert len(private) == 3 and all(row["version"] == 1 for row in private)
        copied, = (row for row in private if row["item_id"] == revised["item_id"])
        assert copied["url"] == revised["url"] and copied["watch"]["links"] == expected_links


def test_parallel_standing(binary, *, sources=False):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "collector.sock"
        (root / "bodies").mkdir()
        (root / "bodies" / "robots").write_text("User-agent: *\nAllow: /\n")
        (root / "bodies" / "item").write_text('<html lang="en"><article><h1>Plain evidence</h1></article></html>')
        (root / "bodies" / "slow").write_text("<article><h1>Standing evidence with language detection</h1></article>")
        entries = []
        for label in ("mission", "plain", "slow", "specialist", "next-mission"):
            host = label + ".test"
            record_source = "press_office" if sources and label == "plain" else "calendar"
            recipe = f'''schema = "ghimera.watch/2"
watch_id = "{label}"
title = "Parallel fixture"
record_source = "{record_source}"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "{label}"
hosts = ["{host}"]
seeds = [{{kind="item",url="https://{host}/item"}}]
'''
            if label == "mission":
                recipe += 'render_html = true\n'
            if sources and label == "plain":
                recipe += 'cookies = { consent = "yes" }\ncookie_reason = "isolated fixture"\n'
            if label == "specialist" and not sources:
                recipe += '\n[sites.grounding]\nquery = "Public material"\n'
            if label != "slow":
                recipe += '\n[sites.extraction]\nlanguage = "en"\n'
            (root / f"{label}.toml").write_text(recipe)
            for path, mime, asset in (
                ("/robots.txt", "text/plain", "robots"),
                ("/item", "text/html", "slow" if label == "slow" else "item"),
            ):
                entries.append({"url": f"https://{host}{path}", "status": 200, "body": asset,
                                "headers": {"content-type": mime}})
        (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in entries))
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "parallel-replay"
sources = ["calendar", "press_office"]
hosts = ["mission.test", "plain.test", "slow.test", "specialist.test", "next-mission.test"]
decision = "collect"
robots = "obey"
''')
        worker = root / "worker.py"
        worker.write_text('''import base64
import hashlib
import json
from pathlib import Path
import sys
import time

root = Path(__file__).parent

def hold(marker, release):
    (root / marker).touch()
    deadline = time.monotonic() + 20
    while not (root / release).exists() and time.monotonic() < deadline:
        time.sleep(0.025)

for line in sys.stdin:
    request = json.loads(line)
    answer = {"schema": request["schema"], "id": request["id"], "ok": True}
    if request["op"] == "hello":
        answer["ops"] = ["render", "ground_search", "detect_language"]
    elif request["op"] == "render":
        hold("mission-acquiring", "release-mission")
        body = base64.b64decode(request["body_b64"])
        digest = hashlib.sha256(body).hexdigest()
        answer.update(html=body.decode(), source_sha256=digest, html_sha256=digest,
                      config_digest="0" * 64, browser_sha256="1" * 64, driver_revision="fixture",
                      resources=0, resources_refused=0)
    else:
        assert request["op"] == "detect_language"
        hold("slow-acquiring", "release-slow")
        answer["language"] = "en"
    print(json.dumps(answer), flush=True)
''')
        command = [binary, "api", *press_office(root), "--parallel-standing", "--socket", str(sock), "--specs", str(root),
                   "--state", str(root / "state"), "--out", str(root / "out"), "--allow-sources", "calendar,press_office",
                   "--replay", str(root), "--decisions", str(root / "decisions.toml"),
                   "--worker", f"{sys.executable} {worker}"]

        def start(label, mode, *, run_now=False):
            options = {"max_requests": 12, "max_seconds": 60} if mode == "mission" else {}
            cfg = request(sock, "configurations", {"id": label, "mode": mode, "recipe": label, **options}, 201)
            options = {"await_rounds": True, "defer_initial_run": True} if mode == "mission" else {}
            if run_now:
                options["run_now"] = True
            return request(sock, "collections", {"configuration_id": label, "revision": cfg["revision"],
                                                   "idempotency_key": label, **options}, 202)["id"]

        def runs(collection):
            return request(sock, f"collections/{collection}/runs")["items"]

        def done(collection):
            return wait_until(lambda: runs(collection), lambda rows: rows and rows[-1]["state"] == "completed")[-1]

        def delivered_urls(destination):
            return {
                row["url"]
                for path in destination.rglob("*.items.jsonl.gz")
                for row in map(json.loads, gzip.decompress(path.read_bytes()).splitlines())
            }

        if sources:
            with service([*command, "--parallel-standing-sources"], sock):
                assert request(sock, "capabilities")["parallel_standing_sources"]
                held = start("mission", "standing", run_now=True)
                wait_until((root / "mission-acquiring").exists, bool)
                try:
                    same = start("specialist", "standing", run_now=True)
                    other = start("plain", "standing", run_now=True)
                    done(other)
                    assert runs(held)[0]["state"] == "running"
                    assert runs(same)[0]["state"] == "queued"
                    assert delivered_urls(root / "out") == {"https://plain.test/item"}
                finally:
                    (root / "release-mission").touch()
                done(held)
                assert "https://mission.test/item" in delivered_urls(root / "out")
            return

        with service(command, sock):
            assert request(sock, "capabilities")["parallel_standing"]
            mission = start("mission", "mission")
            next_mission = start("next-mission", "mission")
            plain = start("plain", "standing")
            slow = start("slow", "standing")
            specialist = start("specialist", "standing")
        due = int(time.time()) + 3.5
        with contextlib.closing(sqlite3.connect(root / "state" / "watch-state.sqlite3")) as db, db:
            db.executemany("UPDATE native_control SET value=json_set(value,'$.next_run_at',?) WHERE kind='collections' AND id=?",
                           ((due, plain), (due, specialist), (due + 1, slow)))
        with service(command, sock):
            request(sock, f"collections/{mission}/rounds", {"round_id": "start", "resume_recipe": True}, 202)
            wait_until((root / "mission-acquiring").exists, bool)
            try:
                next_route = f"collections/{next_mission}"
                capture = {"round_id": "short-capture", "recover_unobserved": True,
                           "leads": [{"site_id": "next-mission", "url": "https://next-mission.test/item"}],
                           "capture": {"max_bytes": 2048, "max_seconds": 0.4, "response_only": True}}
                queued_capture = request(sock, f"{next_route}/rounds", capture, 202)
                capture_route = f"{next_route}/runs/{queued_capture['id']}"
                expired = wait_until(lambda: request(sock, capture_route),
                                     lambda value: value["state"] == "failed", timeout=2)
                assert expired["receipt"]["error"] == "capture_deadline_exceeded" and "started_at" not in expired
                assert runs(mission)[0]["state"] == "running"
                awaiting = request(sock, next_route)
                assert awaiting["state"] == "awaiting_round" and "active_run" not in awaiting
                assert request(sock, f"{next_route}/rounds", {**capture, "round_id": "recover-expiry"}, 202)["id"] == expired["id"]
                assert request(sock, f"{capture_route}/observed", {}) == {"observed": True}
                with contextlib.closing(sqlite3.connect(root / "state" / "watch-state.sqlite3")) as db:
                    assert db.execute("SELECT value FROM native_control WHERE kind='mission_requests' AND id=?",
                                      (next_mission,)).fetchone() is None
                standing = done(plain)
                held, = runs(specialist)
                active, = runs(mission)
                assert active["state"] == "running" and held["state"] == "queued", (active, held)
                assert standing["scheduled_at"] == due and standing["started_at"] >= due, standing
                assert delivered_urls(root / "out") == {"https://plain.test/item"}
                wait_until(lambda: runs(slow), lambda rows: rows and rows[0]["state"] == "running")
                (root / "release-mission").touch()
                finished = done(mission)
                wait_until((root / "slow-acquiring").exists, bool)
                request(sock, f"collections/{next_mission}/rounds",
                        {"round_id": "start", "resume_recipe": True}, 202)
                followup = done(next_mission)
                assert runs(slow)[0]["state"] == "running" and runs(specialist)[0]["state"] == "queued"
            finally:
                (root / "release-mission").touch()
                (root / "release-slow").touch()
            slow_finished = done(slow)
            queued = done(specialist)
            assert standing["finished_at"] < finished["finished_at"] <= followup["started_at"]
            assert followup["finished_at"] < slow_finished["finished_at"] <= queued["started_at"]
            assert queued["scheduled_at"] == due
            assert delivered_urls(root / "out") == {"https://plain.test/item", "https://slow.test/item", "https://specialist.test/item"}
            assert delivered_urls(root / "state" / "missions" / mission) == {"https://mission.test/item"}
            assert delivered_urls(root / "state" / "missions" / next_mission) == {"https://next-mission.test/item"}


def test_private_mission_while_two_standing_sources_are_busy(binary, *, third_slot=False):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock, state, out = root / "api.sock", root / "state", root / "out"
        bodies = root / "bodies"
        bodies.mkdir()
        held_names = ["first", "second", "capture"]
        if third_slot:
            held_names.append("third")
        holds = {name: bodies / name for name in held_names}
        for pipe in holds.values():
            os.mkfifo(pipe, 0o600)
        body = b"<article><h1>Original evidence from the fixture</h1></article>"
        (bodies / "article").write_bytes(body)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        shared_source = "outlet_fetch" if third_slot else "calendar"
        specs = {"first": shared_source, "second": "press_office", "same": shared_source, "broker": "calendar",
                 "third": "outlet_fetch"}
        if third_slot:
            specs["specialist"] = "calendar"
        replay = []
        for name, source in specs.items():
            origin = f"https://{name}.test"
            grounding = '[sites.grounding]\nquery = "Public agenda"\n' if name == "specialist" else ""
            (root / f"{name}.toml").write_text(f'''schema = "ghimera.watch/1"
watch_id = "{name}"
title = "Parallel acquisition fixture"
record_source = "{source}"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "{name}"
hosts = ["{name}.test"]
seeds = [{{kind="item",url="{origin}/article"}}]
{grounding}[sites.extraction]
language = "en"
''')
            replay.extend((
                {"url": origin + "/robots.txt", "status": 200, "body": "robots",
                 "headers": {"content-type": "text/plain"}},
                {"url": origin + "/article", "status": 403 if name == "specialist" else 200,
                 "body": name if name in holds else "article",
                 "headers": {"content-type": "text/html"}},
            ))
        citation = "https://citation.test/agenda"
        if third_slot:
            replay.extend((
                {"url": "https://citation.test/robots.txt", "status": 200, "body": "robots",
                 "headers": {"content-type": "text/plain"}},
                {"url": citation, "status": 200, "body": "article", "headers": {"content-type": "text/html"}},
            ))
        replay.append({"url": "https://broker.test/held", "status": 200, "body": "capture",
                       "headers": {"content-type": "text/html"}})
        (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in replay))
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "parallel-fixture"
sources = ["calendar", "press_office", "outlet_fetch"]
hosts = ["first.test", "second.test", "same.test", "broker.test", "third.test", "specialist.test", "citation.test"]
decision = "collect"
robots = "obey"
''')

        def start(name, mode, key):
            options = {"max_requests": 8, "max_seconds": 45} if mode == "mission" else {}
            cfg = request(sock, "configurations", {"id": name, "mode": mode, "recipe": name, **options}, 201)
            options = {"await_rounds": True, "defer_initial_run": True} if mode == "mission" else {"run_now": True}
            return request(sock, "collections", {"configuration_id": name, "revision": cfg["revision"],
                                                  "idempotency_key": key, **options}, 202)

        def hold(name):
            def writer():
                try:
                    return os.fdopen(os.open(holds[name], os.O_WRONLY | os.O_NONBLOCK), "wb")
                except OSError as error:
                    if error.errno != errno.ENXIO:
                        raise
                    return None

            return wait_until(writer, bool, timeout=5)

        def capture(mission, target, *, seconds=8):
            collection = f"collections/{mission['id']}"
            queued = request(sock, f"{collection}/rounds", {
                "round_id": target, "leads": [{"site_id": "broker", "url": f"https://broker.test/{target}"}],
                "capture": {"max_bytes": 4096, "max_seconds": seconds, "response_only": True},
            }, 202)
            return f"{collection}/runs/{queued['id']}"

        def root_run(collection):
            return f"collections/{collection['id']}/runs/{collection['active_run']}"

        def settled(route):
            return wait_until(lambda: request(sock, route),
                              lambda row: row["state"] in {"completed", "cancelled", "failed"}, timeout=5)

        command = [binary, "api", *press_office(root), "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--allow-sources", "calendar,press_office,outlet_fetch", "--decisions", str(decisions),
                   "--replay", str(root), "--parallel-standing", "--parallel-standing-sources"]
        if third_slot:
            worker = root / "worker.py"
            worker.write_text(f'''import json
import sys

for line in sys.stdin:
    request = json.loads(line)
    answer = {{"schema": request["schema"], "id": request["id"], "ok": True}}
    if request["op"] == "hello":
        answer["ops"] = ["ground_search"]
    else:
        assert request["op"] == "ground_search" and request["query"] == "Public agenda"
        answer.update(provider="fixture", leads=[{{"url": {citation!r}, "title": "Agenda"}}])
    print(json.dumps(answer), flush=True)
''')
            command.extend(("--standing-slots", "3", "--worker", f"{sys.executable} {worker}"))
        with service(command, sock):
            assert request(sock, "capabilities").get("standing_slots", 2) == (3 if third_slot else 2)
            first = start("first", "standing", "first")
            with contextlib.ExitStack() as blocked:
                first_response = blocked.enter_context(hold("first"))
                second = start("second", "standing", "second")
                second_response = blocked.enter_context(hold("second"))
                third = start("third", "standing", "third")
                third_response = blocked.enter_context(hold("third")) if third_slot else None
                same = start("same", "standing", "same")
                mission = start("broker", "mission", "short-original")
                observed = settled(capture(mission, "article", seconds=1.5))
                assert observed["state"] == "completed", observed
                assert request(sock, "capabilities")["parallel_private_mission"] is True
                original = observed["receipt"]["original_response"]
                assert (state / "missions" / mission["id"] / original["key"]).read_bytes() == body
                assert not list(out.rglob("*.items.jsonl.gz"))

                cancelled = start("broker", "mission", "cancel-original")
                held_run = capture(cancelled, "held")
                with hold("capture") as held_response:
                    successor = start("broker", "mission", "next-original")
                    waiting = capture(successor, "article")
                    assert request(sock, waiting)["state"] == "queued"
                    request(sock, f"collections/{cancelled['id']}/actions",
                            {"action": "cancel", "idempotency_key": "cancel"}, 202)
                    held_response.write(body)
                assert settled(held_run)["state"] == "cancelled"
                assert not list((state / "missions" / cancelled["id"]).rglob("*.bin"))
                assert settled(waiting)["state"] == "completed"
                first_run = request(sock, root_run(first))
                assert first_run["state"] == "running"
                assert request(sock, root_run(second))["state"] == "running"
                assert request(sock, root_run(same))["state"] == "queued"
                assert request(sock, root_run(third))["state"] == ("running" if third_slot else "queued")
                if third_slot:
                    specialist = start("specialist", "standing", "specialist")
                    assert request(sock, root_run(specialist))["state"] == "queued"
                second_response.write(body)
                second_response.close()
                if third_response is not None:
                    assert settled(root_run(second))["state"] == "completed"
                    grounded = settled(root_run(specialist))
                    assert grounded["state"] == "completed", grounded
                    assert grounded["receipt"]["grounded"][0]["pages"] == 1, grounded
                    active = request(sock, root_run(first))
                    assert active["state"] == "running" and active["started_at"] == first_run["started_at"]
                    assert request(sock, root_run(third))["state"] == "running"
                    assert request(sock, root_run(same))["state"] == "queued"
                    third_response.write(body)
                    third_response.close()
                    for watch in (third, same):
                        run = settled(root_run(watch))
                        assert run["state"] == "completed", run
                        assert run["receipt"]["feed"]["written"] == 1, run
                    assert request(sock, root_run(first))["state"] == "running"
                first_response.write(body)
            assert settled(root_run(first))["state"] == "completed"
            assert settled(root_run(second))["state"] == "completed"
            assert settled(root_run(same))["state"] == "completed"
            assert settled(root_run(third))["state"] == "completed"


def test_checkpoint_standing_on_stop(binary, *, checkpoint=True, reopen_binary=None,
                                     preserve_report=True):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock, state, out = root / "api.sock", root / "state", root / "out"
        bodies = root / "bodies"
        bodies.mkdir()
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "article").write_text("<article><h1>Original from the stop fixture</h1></article>")
        origin = "https://fixture.test"
        first, missing, second = origin + "/first", origin + "/missing", origin + "/second"
        (root / "standing.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "standing"
title = "Controlled stop fixture"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "fixture"
hosts = ["fixture.test"]
seeds = [{{kind="item",url="{first}"}}, {{kind="item",url="{missing}"}}, {{kind="item",url="{second}"}}]
render_html = true
[sites.extraction]
language = "en"
''')
        rows = [
            {"url": url, "status": 200, "body": asset, "headers": {"content-type": mime}}
            for url, asset, mime in ((origin + "/robots.txt", "robots", "text/plain"),
                                     (first, "article", "text/html"), (second, "article", "text/html"))
        ]
        rows.append({"url": missing, "status": 404, "body": "article",
                     "headers": {"content-type": "text/html"}})
        (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "stop-fixture"
sources = ["outlet_fetch"]
hosts = ["fixture.test"]
decision = "collect"
robots = "obey"
''')
        worker = root / "worker.py"
        worker.write_text(f'''import base64
import hashlib
import json
from pathlib import Path
import sys
import time

root = Path(__file__).parent
for line in sys.stdin:
    request = json.loads(line)
    answer = {{"schema": request["schema"], "id": request["id"], "ok": True}}
    if request["op"] == "hello":
        answer["ops"] = ["render"]
    else:
        assert request["op"] == "render"
        if request["url"] == {second!r}:
            (root / "acquiring-second").touch()
            deadline = time.monotonic() + 15
            while not (root / "release-second").exists() and time.monotonic() < deadline:
                time.sleep(0.025)
        body = base64.b64decode(request["body_b64"])
        digest = hashlib.sha256(body).hexdigest()
        answer.update(html=body.decode(), source_sha256=digest, html_sha256=digest,
                      config_digest="0" * 64, browser_sha256="1" * 64, driver_revision="fixture",
                      resources=0, resources_refused=0)
    print(json.dumps(answer), flush=True)
''')
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--allow-sources", "outlet_fetch", "--decisions", str(decisions),
                   "--replay", str(root), "--parallel-standing-sources", "--workers", "1",
                   "--worker", f"{sys.executable} {worker}"]
        release = root / "release-second"
        with service([*command, "--checkpoint-standing-on-stop"] if checkpoint else command, sock) as proc:
            assert request(sock, "capabilities").get("checkpoint_standing_on_stop", False) is checkpoint
            cfg = request(sock, "configurations", {"id": "fixture", "mode": "standing", "recipe": "standing"}, 201)
            collection = request(sock, "collections", {"configuration_id": cfg["id"], "revision": cfg["revision"],
                                                       "idempotency_key": "stop", "run_now": True}, 202)
            path = f"collections/{collection['id']}/runs/{collection['active_run']}"
            try:
                wait_until((root / "acquiring-second").exists, bool, timeout=5)
                started = request(sock, path)
                assert started["state"] == "running"
                proc.terminate()
                if checkpoint:
                    assert proc.wait(timeout=5) == 0
                else:
                    try:
                        proc.wait(timeout=0.5)
                    except subprocess.TimeoutExpired:
                        pass
                    else:
                        raise AssertionError("The original stop should wait for the held render.")
            finally:
                release.touch()
        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
            stored, = db.execute("SELECT value FROM native_control WHERE kind=? AND id=?",
                                 (f"runs:{collection['id']}", collection["active_run"])).fetchone()
            assert json.loads(stored)["state"] == ("running" if checkpoint else "completed")
            if checkpoint and preserve_report:
                saved, = db.execute("SELECT value FROM native_control WHERE kind=? AND id=?",
                                    ("standing-acquisition-checkpoint", collection["id"])).fetchone()
                saved = json.loads(saved)
                assert saved["run_id"] == collection["active_run"]
                assert "feed" not in saved["receipt"]
        if checkpoint:
            assert len(list(out.rglob("*.items.jsonl.gz"))) == 1
            with service([reopen_binary or binary, *command[1:]], sock):
                finished = wait_until(lambda: request(sock, path), lambda run: run["state"] == "completed")
            assert finished["started_at"] == started["started_at"]
        else:
            finished = json.loads(stored)
        receipt = finished["receipt"]
        missing_reads = [row for row in receipt["refusals"]
                         if row["url"] == missing and row["reason"] == "item_unavailable"]
        assert len(missing_reads) == (2 if checkpoint and preserve_report else 1), receipt
        assert receipt["items_new"] == (2 if not checkpoint or preserve_report else 1), receipt
        assert receipt["sites"]["fixture"]["new"] == receipt["items_new"]
        assert receipt["worker_calls"]["render"]["answered"] >= receipt["items_new"]
        assert sum(host["requests"] for host in receipt["hosts"]) >= (
            7 if checkpoint and preserve_report else 4
        ), receipt
        feed = receipt["feed"]
        assert feed["written"] == 2 and not feed["delivery_pending"], feed
        observed = []
        for batch in feed["batches"]:
            for key in batch["keys"]:
                body = (out / key["key"]).read_bytes()
                assert hashlib.sha256(body).hexdigest() == key["sha256"]
                observed.extend(json.loads(line)["url"] for line in gzip.decompress(body).splitlines())
        assert sorted(observed) == [first, second]
        if checkpoint and preserve_report:
            assert receipt["started_at"] == saved["receipt"]["started_at"]
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                assert db.execute("SELECT 1 FROM native_control WHERE kind=? AND id=?",
                                  ("standing-acquisition-checkpoint", collection["id"])).fetchone() is None


def test_standing_spools_during_acquisition(binary, *, periodic=True, verify_delivery=None, reopen=False,
                                           outlet_overlap=False, ptt_overlap=False, enable_ptt_overlap=True):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock, state, out = root / "api.sock", root / "state", root / "out"
        bodies = root / "bodies"
        bodies.mkdir()
        sibling_origin = "https://sibling.test"
        held = bodies / "held"
        os.mkfifo(held, 0o600)
        body = b"<article><h1>Original evidence from the fixture</h1></article>"
        (bodies / "article").write_bytes(body)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        origin = "https://fixture.test"
        source = "ptt" if ptt_overlap else "outlet_fetch"
        (root / "inbox.toml").write_text(f'''schema = "ghimera.watch/1"
watch_id = "inbox"
title = "Standing delivery fixture"
record_source = "{source}"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "fixture"
hosts = ["fixture.test"]
seeds = [{{kind="item",url="{origin}/first"}}, {{kind="item",url="{origin}/second"}}]
[sites.extraction]
language = "en"
''')
        entries = [
            {"url": origin + route, "status": 200, "body": filename, "headers": {"content-type": content}}
            for route, filename, content in (
                ("/robots.txt", "robots", "text/plain"),
                ("/first", "article", "text/html"), ("/second", "held", "text/html"),
            )
        ]
        if outlet_overlap or ptt_overlap:
            sibling = (root / "inbox.toml").read_text().replace('watch_id = "inbox"', 'watch_id = "sibling"')
            sibling = sibling.replace('hosts = ["fixture.test"]', 'hosts = ["sibling.test"]')
            sibling = sibling.replace(f'{{kind="item",url="{origin}/first"}}, {{kind="item",url="{origin}/second"}}',
                                      f'{{kind="item",url="{sibling_origin}/sibling"}}')
            (root / "sibling.toml").write_text(sibling)
            if ptt_overlap:
                overlap = (root / "inbox.toml").read_text().replace('watch_id = "inbox"', 'watch_id = "overlap"')
                (root / "overlap.toml").write_text(overlap)
                slower = sibling.replace('watch_id = "sibling"', 'watch_id = "slower"')
                (root / "slower.toml").write_text(slower + "\n[pace]\nhourly_cap = 1\n")
            entries.extend([
                {"url": sibling_origin + "/robots.txt", "status": 200, "body": "robots",
                 "headers": {"content-type": "text/plain"}},
                {"url": sibling_origin + "/sibling", "status": 200, "body": "article",
                 "headers": {"content-type": "text/html"}},
            ])
        (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in entries))
        decisions = root / "decisions.toml"
        decisions.write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "standing-fixture"
sources = ["{source}"]
hosts = ["fixture.test", "sibling.test"]
decision = "collect"
robots = "obey"
''')

        def writer():
            try:
                return os.fdopen(os.open(held, os.O_WRONLY | os.O_NONBLOCK), "wb")
            except OSError as error:
                if error.errno != errno.ENXIO:
                    raise
                return None

        def delivery_receipts():
            return [json.loads(line) for path in sorted((state / "receipts").rglob("*.jsonl"))
                    for line in path.read_text().rpartition("\n")[0].splitlines()]

        def rows(receipts):
            for receipt in receipts:
                for key in receipt["keys"]:
                    path = out / key["key"]
                    payload = (path if path.exists() else out / ".shipped" / key["key"]).read_bytes()
                    assert hashlib.sha256(payload).hexdigest() == key["sha256"]
                    yield from map(json.loads, gzip.decompress(payload).splitlines())

        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(out), "--prefix", "fixture/", "--allow-sources", source, "--decisions", str(decisions),
                   "--replay", str(root), "--parallel-standing-sources"]
        if ptt_overlap and enable_ptt_overlap:
            command.append("--parallel-ptt-standing")

        def start_standing(recipe):
            cfg = request(sock, "configurations", {"id": recipe, "mode": "standing", "recipe": recipe}, 201)
            started = request(sock, "collections", {"configuration_id": cfg["id"], "revision": cfg["revision"],
                                                   "idempotency_key": recipe, "run_now": True}, 202)
            return cfg, f"collections/{started['id']}/runs/{started['active_run']}"

        def finished_feed(path):
            finished = wait_until(lambda: request(sock, path), lambda run: run["state"] == "completed")
            return finished["receipt"]["feed"]

        with service(command, sock, expected_returncode=-signal.SIGKILL if reopen else 0) as proc:
            cfg, path = start_standing("inbox")
            with wait_until(writer, bool, timeout=8) as response:
                assert request(sock, path)["state"] == "running"
                deferred = [start_standing(recipe)[1] for recipe in ("overlap", "slower")] if ptt_overlap else []
                if outlet_overlap or ptt_overlap:
                    _, short = start_standing("sibling")
                    if ptt_overlap and not enable_ptt_overlap:
                        assert request(sock, short)["state"] == "queued"
                        response.write(body)
                        return
                    short_feed = finished_feed(short)
                    assert short_feed["written"] == 1 and not short_feed["delivery_pending"], short_feed
                    assert [row["url"] for row in rows(short_feed["batches"])] == [sibling_origin + "/sibling"]
                    assert request(sock, path)["state"] == "running"
                    for run in deferred:
                        assert request(sock, run)["state"] == "queued"
                        collection = run.split("/runs/", 1)[0]
                        request(sock, collection + "/actions", {"action": "pause", "idempotency_key": "pause"}, 202)
                if periodic:
                    emitted = wait_until(delivery_receipts, bool, timeout=40)
                    expected = {origin + "/first"}
                    if outlet_overlap or ptt_overlap:
                        expected.add(sibling_origin + "/sibling")
                    assert {row["url"] for row in rows(emitted)} == expected
                    if verify_delivery:
                        verify_delivery(out, state, cfg["spec_sha256"], emitted)
                else:
                    time.sleep(32)
                    assert not delivery_receipts()
                    with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                        assert db.execute("SELECT sum(item_total) FROM native_outbox").fetchone() == (1,)
                assert request(sock, path)["state"] == "running"
                if reopen:
                    with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                        wait_until(lambda: db.execute(
                            "SELECT count(*) FROM native_control WHERE kind LIKE 'standing-delivery-receipts:%'"
                        ).fetchone()[0], lambda count: count == 1)
                    proc.kill()
                    proc.wait(timeout=5)
                else:
                    response.write(body)
            if not reopen:
                feed = finished_feed(path)
        if reopen:
            with service(command, sock):
                with wait_until(writer, bool, timeout=8) as response:
                    response.write(body)
                feed = finished_feed(path)
        assert feed["written"] == 2 and not feed["delivery_pending"], feed
        published = list(rows(feed["batches"]))
        assert len(published) == 2 and {row["url"] for row in published} == {origin + "/first", origin + "/second"}
        assert len(feed["batches"]) == (2 if periodic else 1)
        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
            assert db.execute("SELECT count(*) FROM native_control WHERE kind LIKE 'standing-delivery-receipts:%'").fetchone() == (0,)


def test_parallel_standing_during_stream(binary, *, bluesky=False, parallel=True):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        sock = root / "api.sock"
        state = root / "state"
        bodies = root / "bodies"
        bodies.mkdir()
        held = bodies / "stream"
        os.mkfifo(held, 0o600)
        (bodies / "item").write_text('<article><h1>Scheduled HTTP evidence</h1></article>')
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (root / "plain.toml").write_text('''schema = "ghimera.watch/2"
watch_id = "parallel-http"
title = "Plain HTTP fixture"
record_source = "calendar"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "plain"
hosts = ["plain.test"]
seeds = [{kind="item",url="https://plain.test/item"}]
[sites.extraction]
language = "en"
''')
        source = "bluesky" if bluesky else "first_alert"
        recipe = f'''schema = "ghimera.watch/2"
watch_id = "parallel-stream"
title = "Native standing stream fixture"
record_source = "{source}"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "stream"
hosts = ["stream.test"]
terms_decision = "fixture.stream"
'''
        entries = [
            {"url": "https://plain.test/robots.txt", "status": 200, "body": "robots",
             "headers": {"content-type": "text/plain"}},
            {"url": "https://plain.test/item", "status": 200, "body": "item",
             "headers": {"content-type": "text/html"}},
        ]
        if bluesky:
            recipe += '''[[sites.seeds]]
kind = "jetstream"
url = "https://stream.test/subscribe"
[sites.seeds.jetstream]
profile_url = "https://stream.test/profile"
profile_terms_decision = "fixture.stream"
canonical_origin = "https://stream.test"
actors = ["did:plc:synthetic"]
'''
            (bodies / "empty").write_bytes(b"")
            (bodies / "profile").write_text(json.dumps({"did": "did:plc:synthetic", "handle": "writer.test"}))
            entries.extend({"url": f"https://stream.test{url}", "status": status, "body": body,
                            "headers": {"content-type": "application/json"}}
                           for url, status, body in (
                               ("/subscribe", 426, "empty"),
                               ("/subscribe?wantedCollections=app.bsky.feed.post&wantedDids=did:plc:synthetic", 101, "stream"),
                               ("/profile?actor=did%3Aplc%3Asynthetic", 200, "profile"),
                           ))
            event = {"kind": "commit", "did": "did:plc:synthetic", "time_us": int((time.time() - 10) * 1_000_000),
                     "commit": {"operation": "create", "collection": "app.bsky.feed.post", "rkey": "fixture",
                                "record": {"text": "Synthetic post", "langs": ["en"],
                                           "createdAt": "2026-12-02T10:15:00Z"}}}
            payload = json.dumps(event) + "\n"
        else:
            recipe += '''seeds = [{kind="first_alert",url="https://stream.test/edits"}]
[sites.first_alert]
provider = "wikimedia_edits"
[sites.first_alert.wikimedia_edits]
stream_seconds = 180
window_seconds = 60
max_window_events = 20
baseline_windows = 1
absolute_floor = 2
multiplier = 2.0
article_url = "https://{language}.example.test/wiki/{title}"
[[sites.first_alert.wikimedia_edits.pages]]
language = "en"
title = "Synthetic page"
'''
            start = int(time.time()) // 60 * 60 - 180
            entries.append({"url": "https://stream.test/edits", "status": 200, "body": "stream",
                            "headers": {"content-type": "text/event-stream"},
                            "stream_started": start, "stream_seconds": 180})
            events = [{"wiki": "enwiki", "type": "edit", "namespace": 0, "title": "Synthetic_page",
                       "timestamp": start + offset, "id": i} for i, offset in enumerate((61, 121, 122, 123), start=1)]
            payload = "".join("data: " + json.dumps(event) + "\n\n" for event in events)
        (root / "stream.toml").write_text(recipe)
        (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in entries))
        (root / "decisions.toml").write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture.stream"
sources = ["{source}"]
hosts = ["stream.test"]
decision = "collect"
robots = "api_terms"
[[decision]]
id = "fixture.plain"
sources = ["calendar"]
hosts = ["plain.test"]
decision = "collect"
robots = "obey"
''')
        command = [binary, "api", "--socket", str(sock), "--specs", str(root), "--state", str(state),
                   "--out", str(root / "out"), "--allow-sources", f"calendar,{source}",
                   "--replay", str(root), "--decisions", str(root / "decisions.toml")]
        if parallel:
            command.append("--parallel-standing")

        def start_collection(label):
            config = request(sock, "configurations", {"id": label, "mode": "standing", "recipe": label}, 201)
            collection = request(sock, "collections", {"configuration_id": label, "revision": config["revision"],
                                                       "idempotency_key": label}, 202)
            return f"collections/{collection['id']}"

        def write_if_reading():
            try:
                return os.fdopen(os.open(held, os.O_WRONLY | os.O_NONBLOCK), "w")
            except OSError as error:
                if error.errno != errno.ENXIO:
                    raise
                return None

        def run_for(route):
            rows = request(sock, f"{route}/runs")["items"]
            return request(sock, f"{route}/runs/{rows[0]['id']}") if rows else None

        def terminal(route):
            return wait_until(lambda: run_for(route), lambda run: run and run["state"] == "completed")

        with service(command, sock):
            stream = start_collection("stream")
            plain = start_collection("plain")
        due = int(time.time()) + 3
        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db, db:
            db.execute("UPDATE native_control SET value=json_set(value,'$.next_run_at',?) WHERE kind='collections' AND id=?",
                       (due, plain.split("/")[1]))
        with service(command, sock):
            request(sock, f"{stream}/actions", {"action": "run_now", "idempotency_key": "hold-stream"}, 202)
            with wait_until(write_if_reading, bool) as pipe:
                try:
                    queued = wait_until(lambda: run_for(plain), bool)
                    assert queued["scheduled_at"] == due
                    if parallel:
                        finished_plain = terminal(plain)
                        assert finished_plain["receipt"]["feed"]["written"] == 1
                    else:
                        assert queued["state"] == "queued"
                    assert run_for(stream)["state"] == "running"
                finally:
                    pipe.write(payload)
            finished_stream = terminal(stream)
            finished_plain = terminal(plain)
            assert finished_stream["receipt"]["feed"]["written"] == 1, finished_stream
            assert finished_plain["receipt"]["feed"]["written"] == 1
            if parallel:
                assert finished_plain["finished_at"] < finished_stream["finished_at"]
            else:
                assert finished_stream["finished_at"] <= finished_plain["started_at"]


def test_browser_resource_respects_native_policy(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock = root / "collector.sock"
        (root / "browser.toml").write_text('''schema = "ghimera.watch/2"
watch_id = "browser"
title = "Browser fixture"
record_source = "calendar"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[[sites]]
site_id = "fixture"
hosts = ["browser.test"]
render_html = true
seeds = [{kind="item", url="https://browser.test/story"}]
[sites.extraction]
body = ["article"]
''')
        (root / "plain.toml").write_text((root / "browser.toml").read_text()
                                          .replace('watch_id = "browser"', 'watch_id = "plain"')
                                          .replace("render_html = true\n", "").replace("/story", "/plain"))
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture"
sources = ["calendar"]
hosts = ["browser.test"]
decision = "collect"
robots = "obey"
''')
        replay = root / "replay"
        bodies = replay / "bodies"
        bodies.mkdir(parents=True)
        original = b"<article></article>"
        entries = []
        for path, mime, body in (
            ("/robots.txt", "text/plain", b"User-agent: *\nDisallow: /private.js\n"),
            ("/story", "text/html", original),
            ("/script.js", "application/javascript", b"public"),
            ("/private.js", "application/javascript", b"restricted"),
            ("/plain", "text/html", b"<article>Plain evidence while the worker starts.</article>"),
        ):
            name = str(len(entries))
            (bodies / name).write_bytes(body)
            entries.append(dict(url="https://browser.test" + path, status=200, body=name,
                                headers={"content-type": mime}))
        entries[1]["header_list"] = [
            ["content-type", "text/html"],
            ["content-security-policy", "default-src 'self'"],
            ["content-security-policy", "script-src 'self'"],
        ]
        (replay / "index.jsonl").write_text("".join(json.dumps(entry) + "\n" for entry in entries))
        worker = root / "worker.py"
        worker.write_text('''import base64
import hashlib
import json
import os
import sys
import time
from pathlib import Path

root = Path(__file__).parent
for line in sys.stdin:
    request = json.loads(line)
    envelope = {key: request[key] for key in ("schema", "id")}
    if request["op"] == "hello":
        if (root / "stall-hello").exists():
            (root / "hello-started").write_text(str(os.getpid()))
            time.sleep(60)
        print(json.dumps(dict(envelope, ok=True, ops=["render"])), flush=True)
        continue
    assert request["op"] == "render"
    if (root / "stall-browser").exists():
        active = root / "render-in-flight"
        active.touch()
        try:
            time.sleep(30)
        finally:
            active.unlink()
    assert [value for name, value in request["headers"] if name == "content-security-policy"] == [
        "default-src 'self'", "script-src 'self'",
    ]
    for url, allowed in (("https://other.test/forbidden", False),
                         ("https://browser.test/private.js", False),
                         ("https://browser.test/script.js", True)):
        print(json.dumps(dict(envelope, resource=url, max_bytes=1024)), flush=True)
        response = json.loads(sys.stdin.readline())
        assert {key: response[key] for key in envelope} == envelope
        assert response["ok"] is allowed
        if allowed:
            assert base64.b64decode(response["body_b64"]) == b"public"
    html = '<article>Rendered evidence with a <a href="/source">source</a>.</article>'
    if (root / "render-edited").exists():
        html = html.replace("Rendered evidence", "Updated evidence")
    print(json.dumps(dict(envelope, ok=True, html=html, resources=3, resources_refused=2,
                          config_digest="0" * 64, browser_sha256="1" * 64, driver_revision="fixture",
                          source_sha256=hashlib.sha256(base64.b64decode(request["body_b64"])).hexdigest(),
                          html_sha256=hashlib.sha256(html.encode()).hexdigest())), flush=True)
''')
        command = [binary, "api", "--state", str(root / "state"), "--out", str(root / "out"),
                   "--socket", str(sock), "--specs", str(root), "--replay", str(replay),
                   "--decisions", str(root / "decisions.toml"), "--allow-sources", "calendar"]
        config = {"id": "browser", "mode": "standing", "recipe": "browser"}
        with service(command, sock):
            assert not request(sock, "capabilities")["render_html"]
            refused = request(sock, "configurations", config, 409)
            assert refused["error"] == "recipe_requires_browser_worker"
        with service(command + ["--worker", f"{sys.executable} {worker}"], sock):
            assert request(sock, "capabilities")["render_html"]
            cfg = request(sock, "configurations", config, 201)
            active = request(sock, "collections", {
                "configuration_id": cfg["id"], "revision": cfg["revision"],
                "idempotency_key": "browser", "run_now": True,
            }, 202)
            collection = f"collections/{active['id']}"
            wait_until(lambda: request(sock, collection), lambda value: "active_run" not in value)
            run = request(sock, f"{collection}/runs")["items"][0]["id"]
            receipt = request(sock, f"{collection}/runs/{run}")["receipt"]
            assert {reason["reason"] for reason in receipt["refusals"]} == {
                "browser_resource_out_of_scope", "robots_disallowed",
            }, receipt
            assert receipt["hosts"][0]["requests"] == 3, receipt
            calls = receipt["worker_calls"]["render"]
            assert calls["answered"] == 1 and calls["failed"] == 0, calls
            assert calls["occupied_seconds"] > 0 and calls["wait_seconds"] >= 0, calls
            summary, = request(sock, f"{collection}/runs")["items"]
            assert summary["worker_calls"] == receipt["worker_calls"]

            (root / "stall-browser").touch()
            mission = request(sock, "configurations", {
                **config, "id": "mission", "mode": "mission", "max_requests": 10, "max_seconds": 60,
            }, 201)
            active = request(sock, "collections", {
                "configuration_id": mission["id"], "revision": mission["revision"], "idempotency_key": "mission",
            }, 202)
            route = f"collections/{active['id']}"
            in_flight = root / "render-in-flight"
            wait_until(in_flight.exists, bool)
            request(sock, f"{route}/actions", {"action": "cancel", "idempotency_key": "cancel"}, 202)
            wait_until(lambda: request(sock, route),
                       lambda value: value["state"] == "cancelled" and "active_run" not in value)
            assert not in_flight.exists()
            summary, = request(sock, f"{route}/runs")["items"]
            failed = summary["worker_calls"]["render"]
            assert failed["answered"] == 0 and failed["failed"] == 1, failed
            assert failed["occupied_seconds"] > 0, failed
            deferred = request(sock, "collections", {
                "configuration_id": mission["id"], "revision": mission["revision"],
                "idempotency_key": "recover-mission", "await_rounds": True, "defer_initial_run": True,
            }, 202)
            abandoned = request(sock, "collections", {
                "configuration_id": mission["id"], "revision": mission["revision"],
                "idempotency_key": "abandon-mission", "await_rounds": True, "defer_initial_run": True,
            }, 202)
        batch, = (root / "out").rglob("*.items.jsonl.gz")
        with gzip.open(batch, "rt") as stream:
            item = json.loads(stream.readline())
        assert item["text"] == "Rendered evidence with a source."
        assert item["watch"]["links"] == ["https://browser.test/source"]
        provider = item["provider_record"]
        assert provider["raw"]["sha256"] == provider["render"]["source_sha256"] == hashlib.sha256(original).hexdigest()

        (root / "stall-browser").unlink()
        (root / "stall-hello").touch()
        (root / "render-edited").touch()
        scheduled = int(time.time()) - 1
        with contextlib.closing(sqlite3.connect(root / "state" / "watch-state.sqlite3")) as db, db:
            db.execute("UPDATE native_control SET value=json_set(value,'$.next_run_at',?) WHERE kind='collections' AND id=?",
                       (scheduled, collection.split("/")[-1]))
        route = f"collections/{deferred['id']}"
        with service(command + ["--worker", f"{sys.executable} {worker}"], sock):
            initial_pid = int((root / "hello-started").read_text())
            assert not Path(f"/proc/{initial_pid}").exists()
            capabilities = request(sock, "capabilities")
            assert capabilities["worker_state"] == "recovering" and not capabilities["render_html"]
            queued = request(sock, f"{route}/rounds", {"round_id": "recovered", "resume_recipe": True}, 202)
            cancelled = f"collections/{abandoned['id']}"
            pending = request(sock, f"{cancelled}/rounds", {"round_id": "cancel", "resume_recipe": True}, 202)
            request(sock, f"{cancelled}/actions", {"action": "cancel", "idempotency_key": "abandon"}, 202)
            wait_until(lambda: request(sock, cancelled), lambda value: value["state"] == "cancelled")
            aborted = request(sock, f"{cancelled}/runs/{pending['id']}")
            assert aborted["state"] == "cancelled" and "started_at" not in aborted
            cfg = request(sock, "configurations", {"id": "plain", "mode": "standing", "recipe": "plain"}, 201)
            plain = request(sock, "collections", {"configuration_id": "plain", "revision": cfg["revision"],
                                                   "idempotency_key": "plain", "run_now": True}, 202)
            plain_route = f"collections/{plain['id']}"
            wait_until(lambda: request(sock, plain_route), lambda value: "active_run" not in value)
            plain_run, = request(sock, f"{plain_route}/runs")["items"]
            assert request(sock, f"{plain_route}/runs/{plain_run['id']}")["receipt"]["feed"]["written"] == 1
            held = request(sock, collection)
            assert held["next_run_at"] == scheduled, held
            assert len(request(sock, f"{collection}/runs")["items"]) == 1
            assert request(sock, f"{route}/runs/{queued['id']}")["state"] == "queued"

            retry_pid = int(wait_until(lambda: (root / "hello-started").read_text().strip(),
                                       lambda value: value.isdigit() and int(value) != initial_pid))
            (root / "stall-hello").unlink()
            wait_until(lambda: request(sock, "capabilities"),
                       lambda value: value["worker_state"] == "ready" and value["render_html"], timeout=25)
            assert not Path(f"/proc/{retry_pid}").exists()
            resumed = wait_until(lambda: request(sock, f"{route}/runs/{queued['id']}"),
                                 lambda value: "receipt" in value)
            assert resumed["receipt"]["feed"]["written"] == 1
            next_run = wait_until(lambda: request(sock, f"{collection}/runs/0000000000000002"),
                                  lambda value: "receipt" in value)
            assert next_run["scheduled_at"] == scheduled
            assert next_run["receipt"]["feed"]["written"] == 1
            assert next_run["receipt"]["worker_calls"]["render"]["answered"] == 1


def test_source_prefix_change_preserves_the_pending_destination(binary, rollback_binary=None, ship_batch=None):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        root = Path(directory)
        out, bodies = root / "out", root / "bodies"
        bodies.mkdir()
        out.mkdir()
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        article = bodies / "article"
        article.write_text("<h1>Article</h1><article>First version</article>")
        (root / "index.jsonl").write_text("\n".join(
            json.dumps({"url": "https://site.example.test/" + path, "body": name, "status": 200,
                        "headers": {"content-type": content_type}})
            for path, name, content_type in (("robots.txt", "robots", "text/plain"), ("post", "article", "text/html"))
        ) + "\n")
        decisions = root / "decisions.toml"
        decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture"
sources = ["forum_web", "outlet_fetch"]
hosts = ["site.example.test"]
decision = "collect"
robots = "obey"
''')
        recipes = []
        for source in ("forum_web", "outlet_fetch"):
            path = root / f"{source}.toml"
            path.write_text(f'''schema = "ghimera.watch/1"
watch_id = "{source}"
title = "Source prefix fixture"
record_source = "{source}"
schedule = "0 0 * * *"
[[sites]]
site_id = "fixture"
hosts = ["site.example.test"]
seeds = [{{url = "https://site.example.test/post", kind = "item"}}]
[sites.extraction]
title = ["h1"]
body = ["article"]
''')
            recipes.append(path)
        overrides = root / "prefixes.json"
        overrides.write_text(json.dumps({"forum_web": "research/ghimera/watch/"}))
        state = root / "state"
        settings = ["--out", out, "--replay", root, "--decisions", decisions,
                    "--allow-sources", "forum_web,outlet_fetch"]

        def invoke(command, *options, code=0, executable=binary):
            proc = subprocess.run([executable, command, *map(str, [*settings, *options])],
                                  capture_output=True, text=True, timeout=15)
            assert proc.returncode == code, (proc.stdout, proc.stderr)
            return [json.loads(line) for line in proc.stdout.splitlines()]

        blocked = out / "external"
        blocked.write_text("fixture spool outage")
        (pending,) = invoke("run", "--state", state, recipes[0], executable=rollback_binary or binary)
        assert pending["feed"]["delivery_pending"] and pending["feed"]["written"] == 0
        blocked.unlink()
        if not rollback_binary:
            with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db, db:
                # Emulate a queued batch created before the output scope was stored.
                db.execute("ALTER TABLE native_outbox DROP COLUMN private_mission")

        mapped = ["--source-prefixes", overrides]
        (preflight,) = invoke("preflight", "--inspect-state", state, *mapped, *recipes, code=1)
        assert preflight["standing_spool_source_prefixes"] == {"forum_web": "research/ghimera/watch/"}
        assert preflight["recipes"][0]["standing_refusal"] == "standing_prefix_change_pending"
        assert preflight["recipes"][1]["ok"] and preflight["recipes"][0]["mission_refusal"] is None
        held, outlet = invoke("run", "--state", state, *mapped, *recipes)
        assert held["what"] == "standing_prefix_change_pending"
        assert outlet["feed"]["written"] == 1
        assert not (out / "research").exists()

        (drained,) = invoke("run", "--state", state, recipes[0])
        batch, = drained["feed"]["batches"]
        old, = batch["keys"]
        assert old["key"].startswith("external/forum_web/")
        old_path = out / old["key"]
        old_body = old_path.read_bytes()
        (preflight,) = invoke("preflight", "--inspect-state", state, *mapped, *recipes, code=1)
        assert preflight["recipes"][0]["standing_refusal"] == "standing_prefix_change_pending"
        assert preflight["recipes"][1]["ok"] and preflight["recipes"][0]["mission_refusal"] is None
        (held,) = invoke("run", "--state", state, *mapped, recipes[0])
        assert held["what"] == "standing_prefix_change_pending"
        assert old_path.read_bytes() == old_body and not (out / "research").exists()

        sock = root / "api.sock"
        api = [binary, "api", *map(str, settings), "--specs", str(root), "--state", str(state), "--socket", str(sock)]

        def settled(run_id):
            path = f"{mission_path}/runs/{run_id}"
            run = wait_until(lambda: request(sock, path), lambda value: "receipt" in value)
            assert run["state"] == "completed", run
            return run["receipt"]

        with service(api, sock):
            config = request(sock, "configurations", {"id": "mission", "mode": "mission", "recipe": "forum_web",
                                                       "max_requests": 10, "max_seconds": 90}, 201)
            mission = request(sock, "collections", {"configuration_id": "mission", "revision": config["revision"],
                                                      "idempotency_key": "mission", "await_rounds": True,
                                                      "defer_initial_run": True}, 202)
            mission_path = f"collections/{mission['id']}"
            private = state / "missions" / mission["id"]
            private.mkdir(mode=0o700, parents=True, exist_ok=True)
            unavailable = private / "evidence"
            unavailable.write_text("fixture mission spool outage")
            queued = request(sock, mission_path + "/rounds", {"round_id": "original", "resume_recipe": True}, 202)
            assert settled(queued["id"])["feed"]["delivery_pending"]
            assert request(sock, "metrics")["outbox"]["items"] == 1

        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
            assert db.execute("SELECT private_mission FROM native_outbox").fetchall() == [(1,)]
        archived = out / ".shipped" / old["key"]
        if ship_batch is None:
            archived.parent.mkdir(parents=True)
            old_path.replace(archived)
        else:
            ship_batch(root, old["key"])
        assert not old_path.exists() and archived.read_bytes() == old_body
        (preflight,) = invoke("preflight", "--inspect-state", state, *mapped, *recipes)
        assert preflight["ok"] and preflight["recipes"][0]["standing_refusal"] is None
        article.write_text("<h1>Article</h1><article>Second version</article>")
        (revised,) = invoke("run", "--state", state, *mapped, recipes[0])
        batch, = revised["feed"]["batches"]
        new, = batch["keys"]
        assert new["key"].startswith("research/ghimera/watch/forum_web/")
        first = json.loads(gzip.decompress(old_body))
        changed = json.loads(gzip.decompress((out / new["key"]).read_bytes()))
        assert (changed["item_id"], changed["version"]) == (first["item_id"], 2)
        assert changed["text"] == "Second version" and archived.read_bytes() == old_body

        unavailable.unlink()
        with service([rollback_binary or binary, *api[1:], "--source-prefixes", str(overrides)], sock):
            retry = request(sock, mission_path + "/actions", {"action": "retry_delivery", "idempotency_key": "retry"}, 202)
            assert settled(retry["id"])["feed"]["written"] == 1
            assert request(sock, "metrics")["outbox"]["items"] == 0
        (mission_batch,) = (private / "evidence").rglob("*.items.jsonl.gz")
        evidence = json.loads(gzip.decompress(mission_batch.read_bytes()))
        assert evidence["text"] == "First version" and evidence["item_id"] != first["item_id"]
        assert not (out / "evidence").exists()


def test_stopping_an_archive_mission_leaves_no_partial_checkpoint(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        bodies, specs = root / "bodies", root / "specs"
        bodies.mkdir()
        specs.mkdir()
        origin = "https://archive.example.test"
        article = origin + "/story"
        (specs / "archive.toml").write_text(f"""schema = "ghimera.watch/1"
watch_id = "archive"
title = "Synthetic archive interruption"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[[sites]]
site_id = "archive"
hosts = ["archive.example.test"]
follow = ['/story$']
max_items_per_run = 1
[[sites.seeds]]
kind = "index"
url = "{origin}/pointer"
index_pointer_pattern = '[.]zip$'
index_url_column = 0
index_files_per_run = 1
[sites.extraction]
language = "en"
""")
        decisions = root / "decisions.toml"
        decisions.write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "archive-fixture"
sources = ["outlet_fetch"]
hosts = ["archive.example.test"]
decision = "collect"
robots = "obey"
""")
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "pointer").write_text(origin + "/archive.zip")
        (bodies / "article").write_text('<article><h1>Story</h1><a href="/source#note">Source</a></article>')
        archived = bodies / "archived"
        with zipfile.ZipFile(archived, "w", compression=zipfile.ZIP_DEFLATED) as archive:
            archive.writestr("rows.tsv", f"{article}\n")
        (root / "index.jsonl").write_text("\n".join(
            json.dumps({"url": origin + route, "status": 200, "body": body, "headers": {"content-type": mime}})
            for route, body, mime in (
                ("/robots.txt", "robots", "text/plain"),
                ("/pointer", "pointer", "text/plain"),
                ("/archive.zip", "response.zip", "application/zip"),
                ("/story", "article", "text/html"),
            )
        ))
        sock, state, out = root / "c.sock", root / "state", root / "out"
        command = [binary, "api", "--state", str(state), "--out", str(out), "--socket", str(sock),
                   "--specs", str(specs), "--replay", str(root), "--decisions", str(decisions),
                   "--allow-sources", "outlet_fetch"]
        response = bodies / "response.zip"

        def open_waiting_writer():
            try:
                return os.open(response, os.O_WRONLY | os.O_NONBLOCK)
            except OSError as exc:
                if exc.errno != errno.ENXIO:
                    raise
                return None

        with service(command, sock):
            for name, seconds in (("cancelled", 30), ("expired", 3)):
                os.mkfifo(response, mode=0o600)
                config = request(sock, "configurations", {
                    "id": name, "mode": "mission", "recipe": "archive", "max_requests": 10, "max_seconds": seconds,
                }, 201)
                mission = request(sock, "collections", {
                    "configuration_id": name, "revision": config["revision"], "idempotency_key": name,
                    "await_rounds": True, "defer_initial_run": True,
                }, 202)
                route = f"collections/{mission['id']}"
                run = request(sock, route + "/rounds", {"round_id": name, "resume_recipe": True}, 202)
                fd = wait_until(open_waiting_writer, lambda value: value is not None)
                try:
                    if name == "cancelled":
                        stopped = request(sock, route + "/actions", {"action": "cancel", "idempotency_key": name}, 202)
                        assert stopped["state"] == "cancelling"
                    else:
                        time.sleep(max(0, mission["deadline"] - time.time()) + 0.05)
                finally:
                    os.set_blocking(fd, True)
                    with os.fdopen(fd, "wb") as stream:
                        stream.write(archived.read_bytes())
                    response.unlink()
                finished = wait_until(lambda: request(sock, f"{route}/runs/{run['id']}"), lambda item: "receipt" in item)
                assert finished["state"] == ("cancelled" if name == "cancelled" else "completed"), finished
                assert finished["receipt"]["feed"]["written"] == 0
                assert all(row["reason"] != "index_unreadable" for row in finished["receipt"]["refusals"])
                with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db:
                    watch = f"mission-{mission['id']}"
                    files = db.execute(
                        "SELECT done FROM native_index_files WHERE watch_id=? AND site_id='archive'", (watch,),
                    ).fetchall()
                    assert files == [(0,)], ("interrupted archive checkpoint", name, files)
                    assert db.execute("SELECT count(*) FROM native_index_links WHERE watch_id=?", (watch,)).fetchone() == (0,)
                assert not list((state / "missions" / mission["id"]).rglob("*.items.jsonl.gz"))

            response.hardlink_to(archived)
            config = request(sock, "configurations", {"id": "standing", "mode": "standing", "recipe": "archive"}, 201)
            standing = request(sock, "collections", {"configuration_id": "standing", "revision": config["revision"],
                                                     "idempotency_key": "standing", "run_now": True}, 202)
            path = f"collections/{standing['id']}/runs/{standing['active_run']}"
            done = wait_until(lambda: request(sock, path), lambda item: "receipt" in item)
            assert done["receipt"]["feed"]["written"] == 1, done
            batch, = out.rglob("*.items.jsonl.gz")
            item = json.loads(gzip.decompress(batch.read_bytes()))
            assert item["url"] == article and item["watch"]["links"] == [origin + "/source#note"]
            assert item["provider_record"]["index_discovery"]["file_sha256"] == hashlib.sha256(archived.read_bytes()).hexdigest()


def test_publisher_feed_headline_corrections_survive_article_304(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock, state, out = root / "c.sock", root / "state", root / "out"
        bodies = root / "bodies"
        bodies.mkdir()
        host = "https://headline.test"
        (root / "news.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "news"
title = "Synthetic publisher headlines"
record_source = "web_news"
schedule = "0 0 29 2 *"
publisher_articles = true
[[sites]]
site_id = "publisher"
hosts = ["headline.test"]
seeds = [{{kind = "feed", url = "{host}/rss"}}, {{kind = "feed", url = "{host}/atom"}}]
[sites.extraction]
body = ["article"]
min_body_chars = 1
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture-headline"
sources = ["web_news"]
hosts = ["headline.test"]
decision = "collect"
robots = "obey"
''')

        def replay(headline, *, feed_status=200, rss_article_status=200):
            rss = ("<rss><channel>" + "".join(
                f"<item><title>{headline} {name}</title><link>{host}/{name}</link>"
                "<pubDate>Tue, 08 Dec 2026 12:34:56 GMT</pubDate></item>"
                for name in ("rss-story", "page-story")
            ) + "</channel></rss>")
            atom = (f'<feed xmlns="http://www.w3.org/2005/Atom"><entry><title>{headline} atom-story</title>'
                    f'<link href="{host}/atom-story"/><published>2026-12-08T05:30:00+09:00</published></entry></feed>')
            rows = []
            for path, status, media, body, etag in (
                ("robots.txt", 200, "text/plain", "User-agent: *\nAllow: /\n", ""),
                ("rss", feed_status, "application/rss+xml", rss, f'"{headline}"'),
                ("atom", feed_status, "application/atom+xml", atom, f'"{headline}"'),
                ("rss-story", rss_article_status, "text/html",
                 '<article><p>Publication <a href="/evidence#section">cites one source.</a></p></article>', '"stable"'),
                ("atom-story", 200, "text/html", "<article><p>Atom coverage.</p></article>", '"stable"'),
                ("page-story", 200, "text/html", "<article><h1>Authoritative title</h1><p>Coverage.</p></article>", '"stable"'),
            ):
                (bodies / path).write_text(body)
                rows.append({"url": f"{host}/{path}", "body": path, "status": status,
                             "headers": {"content-type": media, "etag": etag}})
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, rows)))

        def start(mode):
            options = {"run_now": True} if mode == "standing" else {}
            limits = {"max_requests": 12, "max_seconds": 30} if mode == "mission" else {}
            config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "news", **limits}, 201)
            return request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                 "idempotency_key": mode, **options}, 202)

        def finished(collection, run, count):
            result = wait_until(lambda: request(sock, f"collections/{collection}/runs/{run}"),
                                lambda value: "receipt" in value)
            receipt = result["receipt"]
            assert result["state"] == "completed" and receipt["feed"]["written"] == count, receipt
            return receipt

        def run_now(collection, token):
            return request(sock, f"collections/{collection}/actions",
                           {"action": "run_now", "idempotency_key": token}, 202)["id"]

        def items(directory):
            return [json.loads(line) for path in directory.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(path.read_bytes()).splitlines()]

        command = [binary, "api", "--socket", str(sock), "--state", str(state), "--out", str(out),
                   "--specs", str(root), "--decisions", str(root / "decisions.toml"), "--replay", str(root),
                   "--allow-sources", "web_news"]
        replay("Original")
        with service(command, sock):
            standing = start("standing")
            collection = standing["id"]
            finished(collection, standing["active_run"], 3)
        initial = {row["item_id"]: row for row in items(out)}
        assert initial[host + "/rss-story"]["title"] == "Original rss-story"
        assert initial[host + "/atom-story"]["title"] == "Original atom-story"
        assert initial[host + "/page-story"]["title"] == "Authoritative title"

        replay("Corrected", rss_article_status=304)
        with service(command, sock):
            receipt = finished(collection, run_now(collection, "corrected"), 1)
            assert any(row["url"] == host + "/rss-story" and row["reason"] == "item_unavailable"
                       for row in receipt["refusals"]), receipt

        replay("Corrected", feed_status=304)
        with service(command, sock):
            finished(collection, run_now(collection, "after-restart"), 1)
            finished(collection, run_now(collection, "repeat"), 0)
        updated = {row["item_id"]: row for row in items(out) if row["version"] == 2}
        assert set(updated) == {host + "/rss-story", host + "/atom-story"}
        for url, row in updated.items():
            assert row["title"] == f"Corrected {url.rsplit('/', 1)[1]}"
            assert row["published_at"] == initial[url]["published_at"]
            assert row["watch"]["body_sha256"] == initial[url]["watch"]["body_sha256"]
        assert updated[host + "/rss-story"]["watch"]["links"] == [host + "/evidence#section"]

        replay("Corrected")
        with service(command, sock):
            mission = start("mission")
            finished(mission["id"], mission["active_run"], 3)
        assert {row["item_id"]: (row["title"], row["version"])
                for row in items(state / "missions" / mission["id"])} == {
            host + "/rss-story": ("Corrected rss-story", 1),
            host + "/atom-story": ("Corrected atom-story", 1),
            host + "/page-story": ("Authoritative title", 1),
        }
        assert len(items(out)) == 5


def test_plain_feed_publication_dates_survive_revisits(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        sock, state, out = root / "c.sock", root / "state", root / "out"
        bodies = root / "bodies"
        bodies.mkdir()
        host = "https://press.example.test"
        (root / "feed.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "plain_feed"
title = "Synthetic feed dates"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[[sites]]
site_id = "press"
hosts = ["press.example.test"]
seeds = [{{kind = "feed", url = "{host}/rss"}}, {{kind = "feed", url = "{host}/atom"}}]
follow = ["/story/"]
revisit_after_seconds = [1]
[sites.extraction]
language = "en"
''')
        (root / "decisions.toml").write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture-feed-dates"
sources = ["outlet_fetch"]
hosts = ["press.example.test"]
decision = "collect"
robots = "obey"
''')
        rss = "<rss><channel><item><title>RSS story</title><link>" + host + "/story/rss</link>"
        rss += "<pubDate>Tue, 08 Dec 2026 12:34:56 GMT</pubDate></item></channel></rss>"
        atom = '<feed xmlns="http://www.w3.org/2005/Atom">' + "".join(
            f'<entry><title>Atom story</title><link href="{host}/story/{name}"/>'
            '<published>2026-12-08T05:30:00+09:00</published></entry>'
            for name in ("atom", "dated")
        ) + "</feed>"

        def replay(feed_status, reference):
            pages = (
                ("/robots.txt", "robots", "text/plain", "User-agent: *\nAllow: /\n"),
                ("/rss", "rss", "application/rss+xml", rss),
                ("/atom", "atom", "application/atom+xml", atom),
                ("/story/rss", "story-rss", "text/html",
                 f'<article><h1>RSS story</h1><a href="/evidence#{reference}">Reference</a></article>'),
                ("/story/atom", "story-atom", "text/html", "<article><h1>Atom story</h1><p>Evidence</p></article>"),
                ("/story/dated", "story-dated", "text/html",
                 '<meta property="article:published_time" content="2026-12-07T12:00:00Z">'
                 "<article><h1>Dated story</h1><p>Evidence</p></article>"),
            )
            entries = []
            for path, name, media, body in pages:
                (bodies / name).write_text(body)
                entries.append({"url": host + path, "body": name,
                                "status": feed_status if path in {"/rss", "/atom"} else 200,
                                "headers": {"content-type": media, "etag": '"fixture"'}})
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, entries)))

        def finished(collection, run, count):
            result = wait_until(lambda: request(sock, f"collections/{collection}/runs/{run}"),
                                lambda value: "receipt" in value)
            assert result["state"] == "completed" and result["receipt"]["feed"]["written"] == count, result

        def emitted(directory):
            return [json.loads(line) for path in directory.rglob("*.items.jsonl.gz")
                    for line in gzip.decompress(path.read_bytes()).splitlines()]

        def start(mode):
            options = {"run_now": True} if mode == "standing" else {}
            limits = {"max_requests": 20, "max_seconds": 30} if mode == "mission" else {}
            config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "feed", **limits}, 201)
            return request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                 "idempotency_key": mode, **options}, 202)

        command = [binary, "api", "--socket", str(sock), "--state", str(state), "--out", str(out),
                   "--specs", str(root), "--decisions", str(root / "decisions.toml"), "--replay", str(root),
                   "--allow-sources", "outlet_fetch"]
        expected = {
            host + "/story/rss": "2026-12-08T12:34:56+00:00",
            host + "/story/atom": "2026-12-08T05:30:00+09:00",
            host + "/story/dated": "2026-12-07T12:00:00+00:00",
        }
        replay(200, "first")
        with service(command, sock):
            standing = start("standing")
            finished(standing["id"], standing["active_run"], 3)
        entries = {item["url"]: item for item in emitted(out)}
        published = {url: item["published_at"] for url, item in entries.items()}
        assert published == expected, published
        assert entries[host + "/story/rss"]["watch"]["published_raw"] == "Tue, 08 Dec 2026 12:34:56 GMT"
        # Replay pacing advances an in-memory clock that resets when the daemon restarts.
        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db, db:
            revisitable = db.execute("UPDATE items SET first_seen = ? WHERE watch_id = 'plain_feed'",
                                     (time.time() - 60,)).rowcount
            assert revisitable == 3
        replay(304, "updated")
        with service(command, sock):
            run = request(sock, f"collections/{standing['id']}/actions",
                          {"action": "run_now", "idempotency_key": "revisit"}, 202)
            finished(standing["id"], run["id"], 1)
        changed, = (item for item in emitted(out) if item["version"] > 1)
        assert changed["item_id"] == entries[host + "/story/rss"]["item_id"]
        assert changed["version"] == 2 and changed["published_at"] == expected[changed["url"]]
        assert changed["watch"]["links"] == [host + "/evidence#updated"]

        replay(200, "updated")
        with service(command, sock):
            mission = start("mission")
            finished(mission["id"], mission["active_run"], 3)
        assert {item["url"]: item["published_at"] for item in emitted(state / "missions" / mission["id"])} == expected
        assert len(emitted(out)) == 4


def test_plain_feed_frontier_survives_a_rolling_feed(binary):
    for mode in ("standing", "mission"):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, out = root / "c.sock", root / "state", root / "out"
            replay = root / "replay"
            bodies = replay / "bodies"
            bodies.mkdir(parents=True)
            host = "https://press.example.test"
            dates = {
                "first": "2026-12-06T11:30:00+00:00",
                "brief": "2026-12-07T11:30:00+00:00",
                "later": "2026-12-08T11:30:00+00:00",
            }
            correction = "2026-12-09T11:30:00+00:00"
            (root / "watch.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "rolling_feed"
title = "Synthetic rolling feed"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[[sites]]
site_id = "press"
hosts = ["press.example.test"]
seeds = [{{kind = "feed", url = "{host}/feed"}}]
follow = ["/story/"]
max_items_per_run = 1
[sites.extraction]
language = "en"
''')
            decisions = root / "decisions.toml"
            decisions.write_text('''schema = "ghimera.decisions/1"
[[decision]]
id = "rolling-feed-fixture"
sources = ["outlet_fetch"]
hosts = ["press.example.test"]
decision = "collect"
robots = "obey"
''')

            def publish(entries, *, first_status=200, feed_status=200):
                document = "<feed>" + "".join(
                    f'<entry><title>{name}</title><link href="{host}/story/{name}"/>'
                    f'<published>{date}</published></entry>' for name, date in entries
                ) + "</feed>"
                pages = [
                    ("/robots.txt", "robots", "text/plain", "User-agent: *\nAllow: /\n", 200),
                    ("/feed", "feed", "application/atom+xml", document, feed_status),
                ]
                for name in dates:
                    pages.append((f"/story/{name}", name, "text/html",
                                  f'<article><h1>{name}</h1><a href="/source#{name}">Citation</a></article>',
                                  first_status if name == "first" else 200))
                routes = []
                for path, name, mime, document, status in pages:
                    (bodies / name).write_text(document)
                    routes.append({"url": host + path, "body": name, "status": status, "headers": {
                        "content-type": mime, "etag": '"' + hashlib.sha256(document.encode()).hexdigest() + '"',
                    }})
                (replay / "index.jsonl").write_text("\n".join(map(json.dumps, routes)))

            def finished(run):
                return wait_until(lambda: request(sock, f"{route}/runs/{run}"),
                                  lambda value: "receipt" in value, timeout=20)["receipt"]

            def trigger(name):
                if mode == "mission":
                    run = request(sock, route + "/rounds", {"round_id": name, "resume_recipe": True}, 202)
                else:
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": name}, 202)
                return finished(run["id"])

            def observed():
                folder = out if mode == "standing" else state / "missions" / collection["id"]
                rows = [json.loads(line) for path in folder.rglob("*.items.jsonl.gz")
                        for line in gzip.decompress(path.read_bytes()).splitlines()]
                return {row["url"].rsplit("/", 1)[1]: row for row in sorted(rows, key=lambda item: item["version"])}

            command = [binary, "api", "--socket", str(sock), "--state", str(state), "--out", str(out),
                       "--specs", str(root), "--decisions", str(decisions), "--replay", str(replay),
                       "--allow-sources", "outlet_fetch"]
            publish([(name, dates[name]) for name in ("first", "brief")])
            with service(command, sock):
                budget = {"max_requests": 40, "max_seconds": 90} if mode == "mission" else {}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "watch", **budget}, 201)
                options = {"await_rounds": True, "defer_initial_run": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                             "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                initial = trigger("initial") if mode == "mission" else finished(collection["active_run"])
                assert initial["feed"]["written"] == 1, initial
            first = observed()["first"]

            publish([("later", dates["later"])])
            with service(command, sock):
                assert trigger("feed-rolled")["feed"]["written"] == 1
                assert set(observed()) == {"first", "brief"}, (mode, list(observed()))
            publish([], feed_status=304)
            with service(command, sock):
                assert trigger("drain")["feed"]["written"] == 1
                assert {key: row["published_at"] for key, row in observed().items()} == dates

            publish([("first", correction)], first_status=304)
            with service(command, sock):
                attempt = trigger("unexpected-304")
                assert attempt["feed"]["written"] == 0
                assert any(row["reason"] == "item_unavailable" for row in attempt["refusals"]), attempt
            publish([])
            with service(command, sock):
                assert trigger("correction-after-removal")["feed"]["written"] == 1
                latest = observed()["first"]
                assert latest["published_at"] == correction and latest["version"] == 2
                assert latest["item_id"] == first["item_id"]
                assert latest["watch"]["body_sha256"] == first["watch"]["body_sha256"]
                assert latest["watch"]["links"] == [host + "/source#first"]
                assert trigger("settled")["feed"]["written"] == 0
            if mode == "mission":
                assert not list(out.rglob("*.items.jsonl.gz"))


def test_forum_revisit_retries_incomplete_responses(binary, incumbent=None, *, missing_tail=False):
    fixtures = Path(__file__).resolve().parent / "fixtures"
    recipe = (fixtures / "fivech_v2.toml").read_text()
    recipe = recipe.replace("*/10 * * * *", "0 0 29 2 *").replace("[1800, 3600]", "[1, 2]" if missing_tail else "[1]")
    if missing_tail:
        recipe = recipe.replace("max_items_per_run = 200", "max_items_per_run = 1")
    host = "https://forum.fivech.test"
    thread = host + "/test/read.cgi/fixture/1700000001/"
    tail = thread + "4-n"
    citation = "https://example.invalid/evidence#section"
    tail_html = (fixtures / "fivech_thread_4n.html").read_text().replace(
        "ありえる", f'ありえる <a href="{citation}">source</a>'
    )
    partial = tail_html[:tail_html.index("ありえる")]

    for mode in ("standing", "mission"):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, out = root / "api.sock", root / "state", root / "out"
            replay = root / "replay"
            bodies = replay / "bodies"
            bodies.mkdir(parents=True)
            (root / "watch.toml").write_text(recipe)
            for name in ("fivech_subback.html", "fivech_thread.html"):
                (bodies / name).write_bytes((fixtures / name).read_bytes())
            (bodies / "empty").write_text("")
            if missing_tail:
                (bodies / "fivech_subback.html").write_text(f'<a href="{thread}l50">Thread</a>')
                later = tail_html[tail_html.index('<div id="5"'):]
                later = later.replace('id="5"', 'id="6"').replace('>5</button>', '>6</button>')
                (bodies / "later").write_text(later.replace("&gt;&gt;2-3", "&gt;&gt;5"))

            def publish(status, body, truncated=False):
                (bodies / "tail").write_text(body)
                rows = [
                    {"url": host + "/robots.txt", "status": 404, "body": "empty"},
                    {"url": host + "/fixture/subback.html", "status": 200, "body": "fivech_subback.html"},
                    {"url": thread, "status": 200, "body": "fivech_thread.html"},
                    {"url": tail, "status": status, "body": "tail", "truncated": truncated},
                ]
                if missing_tail:
                    rows.append({"url": thread + "6-n", "status": 200, "body": "later"})
                for row in rows:
                    row["headers"] = {"content-type": "text/html; charset=utf-8"}
                (replay / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))

            command = [binary, "api", "--socket", str(sock), "--state", str(state), "--out", str(out),
                       "--specs", str(root), "--decisions", str(fixtures / "decisions.toml"),
                       "--replay", str(replay), "--allow-sources", "forum_web"]

            def finish(run_id):
                return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                  lambda value: bool(value.get("receipt")))["receipt"]

            def trigger(name):
                if mode == "mission":
                    scope = ({"resume_recipe": True} if name == "initial"
                             else {"leads": [{"site_id": "5ch.fixture", "url": thread + "l50"}]})
                    run = request(sock, route + "/rounds", {"round_id": name, **scope}, 202)
                else:
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": name}, 202)
                return finish(run["id"])

            publish(200, partial, True)
            with service(command, sock):
                budget = {"max_requests": 40, "max_seconds": 90} if mode == "mission" else {}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "watch", **budget}, 201)
                options = {"await_rounds": True, "defer_initial_run": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                             "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                initial = trigger("initial") if mode == "mission" else finish(collection["active_run"])
                assert initial["feed"]["written"] == 4, initial
                if mode == "standing":
                    # Replay pacing moves the in-process clock ahead. The next daemon starts at wall time.
                    due = datetime.fromisoformat(initial["finished_at"]).timestamp() + (2 if missing_tail else 1)
                    wait_until(time.time, lambda now: now >= due)
                cut = trigger("truncated-tail")
                assert cut["feed"]["written"] == 0, (mode, cut)
                assert any(row["url"] == tail and row["reason"] == "item_unavailable" for row in cut["refusals"]), cut

            publish(304, "")
            with service(command, sock):
                unexpected = trigger("unexpected-304")
                assert unexpected["feed"]["written"] == 0, unexpected
                assert any(row["url"] == tail and row["reason"] == "item_unavailable"
                           for row in unexpected["refusals"]), unexpected

            if missing_tail:
                missing_status = 404 if mode == "standing" else 410
                publish(missing_status, "")
                with service(command, sock):
                    absent = trigger("missing-tail")
                    assert absent["feed"]["written"] == 0, absent
                    assert any(row["url"] == tail and row["reason"] == "item_unavailable"
                               for row in absent["refusals"]), absent
                full_thread = bodies / "fivech_thread.html"
                base = full_thread.read_text().partition("</body>")[0]
                full_thread.write_text("<html><title>Thread temporarily unavailable</title></html>")
                with service(command, sock):
                    empty = trigger("empty-canonical-thread")
                    assert empty["feed"]["written"] == 0, empty
                    assert any(row["url"] == thread and row["reason"] == "extraction_failed"
                               for row in empty["refusals"]), empty
                full_thread.write_text(base + tail_html[tail_html.index('<div id="4"'):])
            else:
                publish(200, tail_html)
            with service(command, sock):
                recovered = trigger("recover-thread")
                assert recovered["feed"]["written"] == 3, (mode, recovered)
                if missing_tail:
                    assert trigger("resume-numbered-reads")["feed"]["written"] == 2
                assert trigger("settled")["feed"]["written"] == 0
                folder = out if mode == "standing" else state / "missions" / collection["id"]
                rows = [json.loads(line) for path in folder.rglob("*.items.jsonl.gz")
                        for line in gzip.decompress(path.read_bytes()).splitlines()]
                posts = [row for row in rows if row["watch"]["item_kind"] == "forum_post"]
                assert len(posts) == (6 if missing_tail else 5), posts
                fourth, fifth = [next(row for row in posts if row["item_id"].endswith(f".p{n}")) for n in (4, 5)]
                assert "ありえる" in fourth["text"] and fourth["version"] == 1
                assert fourth["watch"]["links"] == [citation], fourth
                assert fourth["thread"]["parent_id"] == "fixture/1700000001#3", fourth
                assert len(fifth["context"]["answered"]) == 2, fifth
                if mode == "mission":
                    assert not list(out.rglob("*.items.jsonl.gz"))


def test_forum_frontier_survives_a_rolling_board(binary):
    fixtures = Path(__file__).resolve().parent / "fixtures"
    recipe = (fixtures / "fivech_v2.toml").read_text().replace("*/10 * * * *", "0 0 29 2 *")
    recipe = recipe.replace("max_items_per_run = 200", "max_items_per_run = 1")
    original = (fixtures / "fivech_thread.html").read_text()
    host = "https://forum.fivech.test"
    listing = host + "/fixture/subback.html"
    threads = [host + f"/test/read.cgi/fixture/170000000{i}/" for i in (1, 2, 3)]

    for mode in ("standing", "mission"):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, out = root / "api.sock", root / "state", root / "out"
            replay = root / "replay"
            bodies = replay / "bodies"
            bodies.mkdir(parents=True)
            (root / "watch.toml").write_text(recipe)
            (bodies / "empty").write_text("")

            def publish(order, *, has_posts):
                body = "".join(f'<a href="{threads[index]}l50">Thread {index}</a>' for index in order)
                (bodies / "board").write_text(body)
                entries = [(host + "/robots.txt", 404, "empty"), (listing, 200, "board")]
                for i, url in enumerate(threads):
                    html = original.replace("1700000001", f"170000000{i + 1}")
                    if i == 0 and not has_posts:
                        html = "<html><title>Thread temporarily unavailable</title></html>"
                    (bodies / f"thread{i}").write_text(html)
                    entries.append((url, 200, f"thread{i}"))
                (replay / "index.jsonl").write_text("".join(json.dumps({
                    "url": url, "status": status, "body": body,
                    "headers": {"content-type": "text/html; charset=utf-8"},
                }) + "\n" for url, status, body in entries))

            command = [binary, "api", "--socket", str(sock), "--state", str(state), "--out", str(out),
                       "--specs", str(root), "--decisions", str(fixtures / "decisions.toml"),
                       "--replay", str(replay), "--allow-sources", "forum_web"]

            def finish(run_id):
                return wait_until(lambda: request(sock, f"{route}/runs/{run_id}"),
                                  lambda value: bool(value.get("receipt")))["receipt"]

            def trigger(name):
                if mode == "mission":
                    run = request(sock, route + "/rounds", {"round_id": name, "resume_recipe": True}, 202)
                else:
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": name}, 202)
                return finish(run["id"])

            publish([0, 1], has_posts=False)
            with service(command, sock):
                budget = {"max_requests": 40, "max_seconds": 90} if mode == "mission" else {}
                config = request(sock, "configurations", {"id": mode, "mode": mode, "recipe": "watch", **budget}, 201)
                options = {"await_rounds": True, "defer_initial_run": True} if mode == "mission" else {"run_now": True}
                collection = request(sock, "collections", {"configuration_id": mode, "revision": config["revision"],
                                                             "idempotency_key": mode, **options}, 202)
                route = f"collections/{collection['id']}"
                initial = trigger("initial") if mode == "mission" else finish(collection["active_run"])
                assert initial["feed"]["written"] == 0, initial
                assert any(row["url"] == threads[0] and row["reason"] == "extraction_failed"
                           for row in initial["refusals"]), initial

            publish([2], has_posts=True)
            with service(command, sock):
                recovered = [trigger(f"drain-{i}")["feed"]["written"] for i in range(3)]
                assert recovered == [4, 4, 4], (mode, recovered)
                assert trigger("settled")["feed"]["written"] == 0
                folder = out if mode == "standing" else state / "missions" / collection["id"]
                rows = [json.loads(line) for path in folder.rglob("*.items.jsonl.gz")
                        for line in gzip.decompress(path.read_bytes()).splitlines()]
                assert len(rows) == len({row["item_id"] for row in rows}) == 12
                assert {row["url"] for row in rows if row["watch"]["item_kind"] == "forum_thread"} == set(threads)
                assert sum("parent_id" in row.get("thread", {}) for row in rows) == 6
                if mode == "mission":
                    assert not list(out.rglob("*.items.jsonl.gz"))


def test_article_link_policy_refreshes_legacy_validators(binary, incumbent=None, clean_incumbent=False):
    for publisher in (False, True):
        with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
            root = Path(temporary)
            sock, state, out = root / "api.sock", root / "state", root / "out"
            bodies = root / "bodies"
            bodies.mkdir()
            host = "https://publisher.test"
            article = host + "/story"
            source = "web_news" if publisher else "outlet_fetch"
            policy = "publisher_articles = true\n[publisher_limits]\nmax_discovery_requests = 1\nmax_articles = 1" if publisher else ""
            (root / "story.toml").write_text(f'''schema = "ghimera.watch/2"
watch_id = "story"
title = "Synthetic article"
record_source = "{source}"
schedule = "0 0 29 2 *"
{policy}
[pace]
min_delay_seconds = 1
max_delay_seconds = 1
[[sites]]
site_id = "publisher"
hosts = ["publisher.test"]
terms_decision = "publication"
seeds = [{{kind = "item", url = "{article}"}}]
[sites.extraction]
body = ["article"]
min_body_chars = 1
''')
            (root / "decisions.toml").write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "publication"
sources = ["{source}"]
hosts = ["publisher.test"]
decision = "collect"
robots = "obey"
''')
            (bodies / "robots").write_text("User-agent: *\nAllow: /\n")

            def replay(status=200, truncated=False, previous=False):
                href = "/old-source#first" if previous and not incumbent else "/source#section"
                body = (f'<article><p>Coverage cites <a href="{href}">the source</a>.</p>'
                        '<nav><a href="/menus">Navigation</a></nav>'
                        '<a href="/story">This story</a></article>')
                (bodies / "story").write_text(body if status == 200 else "")
                entries = [
                    {"url": host + "/robots.txt", "status": 200, "body": "robots",
                     "headers": {"content-type": "text/plain"}},
                    {"url": article, "status": status, "body": "story", "truncated": truncated,
                     "headers": {"content-type": "text/html", "etag": '"stable"'}},
                ]
                (root / "index.jsonl").write_text("".join(json.dumps(row) + "\n" for row in entries))

            args = ["api", "--socket", str(sock), "--state", str(state), "--out", str(out), "--specs", str(root),
                    "--decisions", str(root / "decisions.toml"), "--replay", str(root), "--allow-sources", source]

            def finish(run_id):
                run = wait_until(lambda: request(sock, f"{route}/runs/{run_id}"), lambda value: "receipt" in value)
                return run["receipt"]

            def rescan(token, status=200, truncated=False):
                replay(status, truncated=truncated)
                with service([binary, *args], sock):
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": token}, 202)
                    receipt = finish(run["id"])
                    if publisher:
                        assert receipt["publisher_budget"]["article_requests"] == 1
                    return receipt

            replay(previous=True)
            with service([incumbent or binary, *args], sock):
                config = request(sock, "configurations", {"id": "standing", "mode": "standing", "recipe": "story"}, 201)
                collection = request(sock, "collections", {"configuration_id": "standing", "revision": config["revision"],
                                                           "idempotency_key": "start", "run_now": True}, 202)
                route = f"collections/{collection['id']}"
                assert finish(collection["active_run"])["feed"]["written"] == 1
            if not incumbent:
                with sqlite3.connect(state / "watch-state.sqlite3") as database:
                    if publisher:
                        etag, modified, stored = database.execute(
                            "SELECT etag,last_modified,content_sha256 FROM items WHERE watch_id='story'").fetchone()
                        observation = hashlib.sha256(stored.encode()).hexdigest()
                        legacy = hashlib.sha256(json.dumps([article, etag, modified, observation],
                                                          separators=(",", ":")).encode()).hexdigest()
                        database.execute("UPDATE native_control SET value=json_set(value,'$.validator_binding',?) "
                                         "WHERE kind='publisher_discovery:story'", (legacy,))
                    else:
                        database.execute("DELETE FROM native_control WHERE kind='article_validators:story'")

            for token, status, truncated in (("unconditional-304", 304, False), ("truncated", 200, True),
                                               ("still-unconditional", 304, False)):
                rejected = rescan(token, status, truncated)
                assert rejected["feed"]["written"] == 0
                assert any(row["reason"] == "item_unavailable" for row in rejected["refusals"]), rejected
            assert rescan("full-body")["feed"]["written"] == (0 if clean_incumbent else 1)
            duplicate = rescan("conditional-restored", 304)
            assert duplicate["feed"]["written"] == 0 and not duplicate["refusals"], duplicate
            if clean_incumbent:
                replay()
                with service([incumbent, *args], sock):
                    run = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "rollback"}, 202)
                    receipt = finish(run["id"])
                    assert receipt["feed"]["written"] == 0 and not receipt["refusals"], receipt
            items = sorted((json.loads(line) for path in out.rglob("*.items.jsonl.gz")
                            for line in gzip.decompress(path.read_bytes()).splitlines()), key=lambda row: row["version"])
            if clean_incumbent:
                original, = items
                assert original["version"] == 1 and original["watch"]["links"] == [host + "/source#section"]
                continue
            assert len(items) == 2
            old, new = items
            assert old["item_id"] == new["item_id"] and old["text"] == new["text"]
            assert (old["version"], new["version"]) == (1, 2)
            assert new["watch"]["links"] == [host + "/source#section"]
            if incumbent:
                assert article in old["watch"]["links"] and new["watch"]["body_sha256"] == old["watch"]["body_sha256"]


if __name__ == "__main__":
    test_article_link_policy_refreshes_legacy_validators(*sys.argv[1:])
    test_discord_public_exclusions_cover_resumed_redirects(*sys.argv[1:])
    test_discord_public_redirect_keeps_validators_with_their_page(*sys.argv[1:])
    test_forum_frontier_survives_a_rolling_board(*sys.argv[1:])
    test_forum_revisit_retries_incomplete_responses(*sys.argv[1:])
    test_forum_revisit_retries_incomplete_responses(*sys.argv[1:], missing_tail=True)
    test_plain_feed_frontier_survives_a_rolling_feed(*sys.argv[1:])
    test_publisher_feed_headline_corrections_survive_article_304(*sys.argv[1:])
    test_plain_feed_publication_dates_survive_revisits(*sys.argv[1:])
    test_ptt_origin_spool(*sys.argv[1:])
    test_gateway_status(*sys.argv[1:])
    test_deployment_preflight(*sys.argv[1:])
    test_first_alert_syndication_links(*sys.argv[1:])
    test_source_prefix_change_preserves_the_pending_destination(*sys.argv[1:])
    test_preflight_provider_credentials(*sys.argv[1:])
    test_resolve_shared_mission_site(*sys.argv[1:])
    test_preflight_checks_saved_mission_leads(*sys.argv[1:])
    test_preflight_reports_saved_watch_request_delivery(*sys.argv[1:])
    test_lease_precedes_sqlite(*sys.argv[1:])
    test_growth_can_be_turned_on_and_off_for_a_running_5ch_watch(*sys.argv[1:])
    main(*sys.argv[1:])
    test_search_engines(*sys.argv[1:])
    test_grounding(*sys.argv[1:])
    test_watch_request(*sys.argv[1:])
    test_watch_media(*sys.argv[1:])
    test_watch_media(*sys.argv[1:], scoped=True)
    test_api_seed(*sys.argv[1:])
    test_discord_replay(*sys.argv[1:])
    test_discord_public_messages(*sys.argv[1:])
    test_discord_public_pagination(*sys.argv[1:])
    test_youtube_atom(*sys.argv[1:])
    test_youtube_comments(*sys.argv[1:])
    test_youtube_video_enrichment(*sys.argv[1:])
    test_bluesky_jetstream(*sys.argv[1:])
    test_offline_documents(*sys.argv[1:])
    test_publisher_articles(*sys.argv[1:])
    test_publisher_articles(*sys.argv[1:], seed_kind="sitemap")
    test_publisher_articles(*sys.argv[1:], import_html=True)
    test_publisher_articles(*sys.argv[1:], pdf=True)
    test_publisher_articles(*sys.argv[1:], pdf=True, document=True)
    test_publisher_articles(*sys.argv[1:], pdf=True, document=True, rotate_document=True)
    test_watch_pdf_text_restores_the_incumbent_date_fallback(*sys.argv[1:])
    test_overlapping_publisher_routes_settle_one_article_version(*sys.argv[1:])
    test_rendered_barriers_keep_the_affected_route_pending(*sys.argv[1:])
    test_publisher_rendering_keeps_article_evidence_and_scope(*sys.argv[1:])
    test_publisher_discovery_rechecks_an_unchanged_feed_at_a_new_url(*sys.argv[1:])
    test_publisher_rejects_validators_from_a_redirected_article_or_sitemap(*sys.argv[1:])
    test_publisher_redirects_honor_site_exclusions(*sys.argv[1:])
    test_watch_redirects_honor_site_exclusions(*sys.argv[1:])
    test_publisher_budgets_rotate_sites_and_stop_at_the_delivery_cap(*sys.argv[1:])
    test_publisher_refresh_keeps_active_revision_and_site_history(*sys.argv[1:])
    test_publisher_extraction_refresh_reprojects_only_the_changed_outlet(*sys.argv[1:])
    test_publisher_inline_comments_resume_and_keep_a_private_mission(*sys.argv[1:])
    test_publisher_comment_pagination_shares_the_budget_and_resumes(*sys.argv[1:])
    test_publisher_comment_pagination_shares_the_budget_and_resumes(*sys.argv[1:], replace_entry=True)
    test_publisher_comment_pagination_shares_the_budget_and_resumes(*sys.argv[1:], rendered_barrier=True)
    test_publisher_replacement_thread_progresses_while_the_old_page_retries(*sys.argv[1:])
    test_publisher_json_comments_resume_an_admitted_cursor(*sys.argv[1:])
    test_publisher_json_comments_resume_an_admitted_cursor(*sys.argv[1:], preview=True)
    test_standing_publisher_comments_revisit_an_unchanged_article(*sys.argv[1:])
    test_standing_publisher_comments_revisit_an_unchanged_article(*sys.argv[1:], rotate_entry=True)
    test_standing_publisher_comments_revisit_an_unchanged_article(*sys.argv[1:], permalink_edit=True)
    test_standing_publisher_comments_revisit_an_unchanged_article(*sys.argv[1:], section_edit=True)
    test_parallel_standing(*sys.argv[1:])
    test_parallel_standing(*sys.argv[1:], sources=True)
    test_private_mission_while_two_standing_sources_are_busy(*sys.argv[1:])
    test_private_mission_while_two_standing_sources_are_busy(*sys.argv[1:], third_slot=True)
    test_checkpoint_standing_on_stop(*sys.argv[1:])
    test_standing_spools_during_acquisition(*sys.argv[1:])
    test_standing_spools_during_acquisition(*sys.argv[1:], outlet_overlap=True)
    test_standing_spools_during_acquisition(*sys.argv[1:], ptt_overlap=True)
    test_parallel_standing_during_stream(*sys.argv[1:])
    test_parallel_standing_during_stream(*sys.argv[1:], bluesky=True)
    test_parallel_standing_during_stream(*sys.argv[1:], parallel=False)
    test_browser_resource_respects_native_policy(*sys.argv[1:])
    test_stopping_an_archive_mission_leaves_no_partial_checkpoint(*sys.argv[1:])
