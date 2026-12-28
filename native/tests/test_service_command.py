"""The api command with --service, and the delivery command, as programs. Loopback and made-up pages only."""

import concurrent.futures
import contextlib
import gzip
import hashlib
import http.client
import http.server
import json
import os
import signal
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import tomllib
from pathlib import Path

from control_fixtures import request, wait_until

TOKEN = "fixture-owner"
TARGET = 'schema = "ghimera.delivery-target/1"\nid = "far_side"\nrevision = "1"\n'
STORE = "max_items = 100\nmax_item_bytes = 1000000\nmax_total_item_bytes = 10000000\ndatabase_timeout_seconds = 5.0\n"

WORKER = '''import base64, hashlib, json, sys, time
from pathlib import Path

root = Path(__file__).parent
for line in sys.stdin:
    ask = json.loads(line)
    out = {"schema": ask["schema"], "id": ask["id"], "ok": True}
    if ask["op"] == "hello":
        out["ops"] = ["render"]
    else:
        name = ask["url"].rsplit("/", 1)[-1]
        if name.startswith("held"):
            (root / ("began-" + name)).touch()
            deadline = time.monotonic() + 20
            while not (root / ("free-" + name)).exists() and time.monotonic() < deadline:
                time.sleep(0.02)
        if name == "held-one" and (root / "fail-once").exists():
            (root / "fail-once").unlink()
            sys.exit(7)
        body = base64.b64decode(ask["body_b64"])
        digest = hashlib.sha256(body).hexdigest()
        out.update(html=body.decode(), source_sha256=digest, html_sha256=digest, config_digest="0" * 64,
                   browser_sha256="1" * 64, driver_revision="fixture", resources=0, resources_refused=0)
    print(json.dumps(out), flush=True)
'''


def recipe(name):
    seeds = ", ".join(f'{{kind = "item", url = "https://{name}.test/{page}"}}' for page in ("plain", f"held-{name}"))
    return f'''schema = "ghimera.watch/2"
watch_id = "{name}"
title = "Service fixture"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "{name}"
hosts = ["{name}.test"]
seeds = [{seeds}]
render_html = true
[sites.extraction]
language = "en"
'''


class Fixture:
    names = ("one", "two", "three")

    def __init__(self, binary, root):
        self.binary, self.root, self.sock = binary, root, root / "api.sock"
        (root / "bodies").mkdir()
        (root / "bodies/robots").write_text("User-agent: *\nAllow: /\n")
        rows = []
        for name in self.names:
            (root / f"{name}.toml").write_text(recipe(name))
            rows.append((f"https://{name}.test/robots.txt", "robots", "text/plain"))
            for page in ("plain", f"held-{name}"):
                (root / "bodies" / f"{name}-{page}").write_text(f"<article><h1>{name} {page}</h1><p>Evidence.</p></article>")
                rows.append((f"https://{name}.test/{page}", f"{name}-{page}", "text/html"))
        (root / "index.jsonl").write_text("".join(
            json.dumps({"url": url, "status": 200, "body": body, "headers": {"content-type": kind}}) + "\n" for url, body, kind in rows))
        hosts = json.dumps([f"{name}.test" for name in self.names])
        (root / "decisions.toml").write_text(f'''schema = "ghimera.decisions/1"
[[decision]]
id = "fixture"
sources = ["outlet_fetch"]
hosts = {hosts}
decision = "collect"
robots = "obey"
''')
        (root / "worker.py").write_text(WORKER)
        self.port = 0

    def settings(self, more=""):
        (self.root / "service.settings").write_text(
            'schema = "ghimera.native-service/1"\nport = 0\ncredential_environment_variable = "GHN_FIXTURE_TOKEN"\n' + more)

    @contextlib.contextmanager
    def running(self, *options, kill=False, queue=None, replay=True):
        command = [self.binary, "api", "--socket", str(self.sock), "--specs", str(self.root), "--state", str(self.root / "state"),
                   *(["--delivery-queue", str(queue)] if queue else ["--out", str(self.root / "out")]), "--allow-sources", "outlet_fetch", "--decisions", str(self.root / "decisions.toml"),
                   *(["--replay", str(self.root)] if replay else []), "--worker", f"{sys.executable} {self.root / 'worker.py'}", "--worker-pool", str(self.root / "pool.settings"),
                   "--service", str(self.root / "service.settings"), *options]
        (self.root / "pool.settings").write_text(f'schema = "ghimera.worker-pool/1"\nprocesses = 3\ndirectory = "{self.root / "private"}"\n')
        with (self.root / "log").open("w") as log, (self.root / "errors").open("w") as errors:
            proc = subprocess.Popen(command, stdout=log, stderr=errors, env=dict(os.environ, GHN_FIXTURE_TOKEN=TOKEN))
        try:
            output = wait_until(lambda: (self.root / "log").read_text(), lambda text: "\n" in text or proc.poll() is not None)
            assert output, (self.root / "errors").read_text()
            ready = json.loads(output.splitlines()[0])
            assert ready.get("schema") == "ghimera.collection-health/1", ready
            self.port = ready["address"][1]
            yield proc
            if not kill and proc.poll() is None:
                proc.terminate()
                assert proc.wait(timeout=15) == 0, (self.root / "errors").read_text()
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)
            assert TOKEN not in (self.root / "log").read_text() + (self.root / "errors").read_text()

    def http(self, method, route, payload=None, *, token=TOKEN, status=200):
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)) as conn:
            body = payload if isinstance(payload, (bytes, type(None))) else json.dumps(payload)
            conn.request(method, route, body, {"Authorization": f"Bearer {token}"})
            reply = conn.getresponse()
            text = reply.read()
            assert reply.status == status, (reply.status, status, text)
            assert TOKEN.encode() not in text
            return json.loads(text)

    def mission(self, name, key=None, status=202, **more):
        config = self.http("POST", "/v1/configurations", {"id": name, "mode": "mission", "recipe": name, "max_requests": 50, "max_seconds": 60}, status=201)
        return self.http("POST", "/v1/collections", {"configuration_id": name, "revision": config["revision"], "idempotency_key": key or name, **more}, status=status)

    def act(self, mission, action, status=202, key=None):
        return self.http("POST", f"/v1/collections/{mission['id']}/actions", {"action": action, "idempotency_key": key or action}, status=status)

    def reach(self, mission, state):
        return wait_until(lambda: self.http("GET", f"/v1/collections/{mission['id']}"), lambda value: value["state"] == state)

    def began(self, name):
        wait_until((self.root / f"began-held-{name}").exists, bool)

    def free(self, name):
        (self.root / f"free-held-{name}").touch()

    def items(self, mission):
        run, = self.http("GET", f"/v1/collections/{mission['id']}/runs")["items"]
        receipt = self.http("GET", f"/v1/collections/{mission['id']}/runs/{run['id']}")["receipt"]
        assert receipt["feed"]["written"] == 2, receipt
        return receipt


@contextlib.contextmanager
def fixture(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as directory:
        yield Fixture(binary, Path(directory))


def test_the_http_port_health_and_settings_report(binary):
    with fixture(binary) as f:
        f.settings()
        with f.running():
            f.http("GET", "/health", token="wrong", status=401)
            health = f.http("GET", "/health")
            assert health["phase"] == "running" and health["jobs"] == 0 and health["capacity"] is None
            assert health["disk_free_bytes"] > 0 and health["retained_archive_bytes"] == 0 and "recovery_holds" not in health
            manifest = f.http("GET", "/manifest")
            assert manifest["service"]["max_connections"] == 16 and manifest["service"]["host"] == "127.0.0.1"
            assert manifest["collector"]["worker"] == sys.executable and str(f.root / "worker.py") not in json.dumps(manifest)
            assert manifest["policy_sha256"] == health["policy_sha256"]
            assert f.http("GET", "/v1/capabilities") == request(f.sock, "capabilities")
            assert f.http("GET", "/v1/nothing", status=404) == {"error": "unknown_route"}
            f.http("PUT", "/v1/configurations", {"id": "x"}, status=400)
            f.http("GET", "/deliveries/" + "0" * 64, status=404)
            f.free("one")
            done = f.mission("one")
            f.reach(done, "completed")
            f.items(done)
            health = f.http("GET", "/health")
            assert health["states"]["completed"] == 1 and health["retained_archive_bytes"] > 0
            assert f.act(done, "forget")["state"] == "forgotten"
            assert f.http("GET", "/health")["jobs"] == 0
            f.http("GET", f"/v1/collections/{done['id']}", status=404)
            assert list((f.root / "state/missions" / done["id"]).rglob("*.items.jsonl.gz"))


def test_a_mission_pauses_where_it_is_and_goes_on_under_the_same_run(binary):
    with fixture(binary) as f:
        f.settings()
        with f.running():
            mission = f.mission("one")
            f.began("one")
            before = f.http("GET", f"/v1/collections/{mission['id']}")
            assert f.act(mission, "pause")["state"] == "pausing"
            f.act(mission, "resume", 409, "too-early")
            f.free("one")
            paused = f.reach(mission, "paused")
            assert paused["active_run"] == before["active_run"]
            time.sleep(1.2)
            assert f.http("GET", f"/v1/collections/{mission['id']}") == paused
            f.act(mission, "retry_delivery", 409)
            resumed = f.act(mission, "resume")
            assert resumed["deadline"] - before["deadline"] >= 1.2 and "put_off_at" not in resumed
            f.reach(mission, "completed")
            receipt = f.items(mission)
            assert receipt["run_id"].endswith(before["active_run"])

            waiting = f.mission("two", defer_initial_run=True, await_rounds=True)
            assert f.act(waiting, "pause")["state"] == "paused"
            f.http("POST", f"/v1/collections/{waiting['id']}/rounds", {"round_id": "r", "leads": [{"site_id": "two", "url": "https://two.test/plain"}]}, status=409)
            assert f.act(waiting, "resume")["state"] == "awaiting_round"
            f.act(waiting, "pause", key="again")
            assert f.act(waiting, "cancel")["state"] == "cancelled"

            stopped = f.mission("three")
            f.began("three")
            f.act(stopped, "pause")
            f.act(stopped, "cancel")
            f.free("three")
            assert "put_off_at" not in f.reach(stopped, "cancelled")


def test_offline_maintenance_preserves_admission_and_delivery(binary):
    with fixture(binary) as f:
        f.settings()
        state = f.root / "state"
        snapshot = f.root / "backup"
        restored = f.root / "restored"

        def maintain(*args, ok=True):
            result = subprocess.run([binary, "maintenance", *args], capture_output=True)
            assert (result.returncode == 0) == ok, (args, result.stderr, result.stdout)
            return json.loads(result.stdout) if ok else None

        with f.running():
            f.free("one")
            mission = f.mission("one")
            f.reach(mission, "completed")
            receipt = f.items(mission)
            maintain("backup", state, snapshot, "--apply", ok=False)
            assert not snapshot.exists()
        initial = maintain("audit", state)
        assert initial["database"] == "ok" and initial["checked_batches"] == 1
        assert initial["checked_originals"] > 0
        for kind in ("*.items.jsonl.gz", "*.html.gz"):
            evidence = next(state.rglob(kind))
            held = evidence.read_bytes()
            evidence.write_bytes(held[:-1] + bytes([held[-1] ^ 1]))
            maintain("audit", state, ok=False)
            evidence.write_bytes(held)
        report = f.root / "audit.json"
        report.write_text(json.dumps(initial))
        (state / "sample").write_bytes(b"x" * 8192)
        forecast = maintain("audit", state, report)
        assert forecast["bytes_per_second"] > 0 and forecast["estimated_seconds_to_full"] > 0
        assert not maintain("backup", state, snapshot)["applied"] and not snapshot.exists()
        backup = maintain("backup", state, snapshot, "--apply")
        digest = backup["sha256"]
        assert maintain("verify", snapshot, digest)["files"] == backup["files"]
        restore = ("restore", snapshot, restored, digest, "--current", state)
        review = maintain(*restore)
        assert review["current_matches"] and not review["applied"]
        token = review["review_digest"]
        confirm = ("--reconciled", token, "--apply")
        maintain("restore", snapshot, restored, "0" * 64, ok=False)
        maintain("restore", snapshot, restored, digest, "--apply", ok=False)
        maintain("restore", snapshot, restored, digest, *confirm, ok=False)
        maintain("restore", snapshot, f.root / "elsewhere", digest, "--current", state, *confirm, ok=False)
        # Changes after review must invalidate the decision, even when the
        # operator still has the correct backup and uses its original digest.
        (state / "newer").write_bytes(b"later event")
        refused = maintain(*restore)
        assert refused["refusal"] == "current_state_diverged" and "review_digest" not in refused
        maintain(*restore, *confirm, ok=False)
        assert not restored.exists()
        (state / "newer").unlink()
        maintain(*restore, *confirm)
        maintain(*restore, *confirm, ok=False)
        state.rename(f.root / "original")
        restored.rename(state)
        with f.running():
            assert f.mission("one") == mission
            assert f.items(mission) == receipt
        (snapshot / "extra").write_text("changed")
        maintain("verify", snapshot, digest, ok=False)
        (state / "link").symlink_to(f.root)
        maintain("backup", state, restored, "--apply", ok=False)
        assert not restored.exists()
        (state / "link").unlink()
        with sqlite3.connect(state / "watch-state.sqlite3") as db:
            db.execute("INSERT INTO native_control VALUES ('trigger-pending','missing','1')")
        maintain("audit", state, ok=False)


def test_storage_contention_and_worker_exit_are_isolated(binary):
    with fixture(binary) as f:
        f.settings("[jobs]\nmax_active_jobs=2\n[resources]\nmax_active=2\n")
        (f.root / "fail-once").touch()
        with f.running():
            first = f.mission("one")
            f.began("one")
            second = f.mission("two")
            f.began("two")
            f.free("one")
            f.reach(first, "completed")
            assert not (f.root / "fail-once").exists()
            route = "/v1/collections/" + first["id"] + "/runs/0000000000000001"
            receipt = f.http("GET", route)["receipt"]
            assert receipt["worker_calls"]["render"]["failed"] == 1, receipt
            assert receipt["feed"]["written"] == 1 and receipt["refusals"], receipt

            # A real conflicting writer must not consume a second idempotency
            # key or cause the original admission to be lost.
            with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db:
                db.execute("BEGIN IMMEDIATE")
                with concurrent.futures.ThreadPoolExecutor(1) as submit:
                    pending = submit.submit(f.mission, "one", "later")
                    time.sleep(0.2)
                    blocked = not pending.done()
                    db.rollback()
                    later = pending.result(timeout=10)
                    assert blocked
            f.free("two")
            for job in (second, later):
                f.reach(job, "completed")
                f.items(job)
            assert f.mission("one", "later") == later
            assert f.http("GET", route)["receipt"] == receipt
        assert json.loads(subprocess.check_output([
            binary, "maintenance", "audit", f.root / "state"]))["checked_batches"] == 3


def test_shared_resources(binary):
    with fixture(binary) as f:
        f.settings("[jobs]\nmax_active_jobs=3\n[resources]\nmax_active=2\nmax_per_host=1\nmax_process_rss_bytes=1073741824\nmin_temp_free_bytes=1\n")
        with f.running():
            def change(scheduler, status=200, **overrides):
                return f.http("POST", "/v1/operations/limits", dict(
                    revision=scheduler["revision"], limits={**scheduler["limits"], **overrides}), status=status)

            base = f.http("GET", "/v1/operations")["scheduler"]
            change(base, 400, max_active=3)
            first = f.mission("one")
            f.began("one")
            other = f.mission("one", "again")
            assert f.http("GET", "/v1/operations/" + other["id"])["waiting_for"] == "host_capacity"
            second = f.mission("two")
            f.began("two")
            tight = change(base, max_active=1)
            assert tight["active"] == 2
            change(base, 409)
            f.free("one")
            f.reach(first, "completed")
            assert f.http("GET", "/v1/operations/" + other["id"])["waiting_for"] == "global_capacity"
            f.free("two")
            f.reach(second, "completed")
            f.reach(other, "completed")
            assert tight["process_rss_bytes"] > 0 and tight["temp_available_bytes"] > 0
            ram = change(tight, max_process_rss_bytes=1)
            assert ram["pressure_reason"] == "memory_pressure"
            assert f.mission("three", status=409)["error"] == "memory_pressure"
            tmp = change(ram, max_process_rss_bytes=2**30, min_temp_free_bytes=2**55)
            assert tmp["pressure_reason"] == "temporary_storage_pressure"
            assert f.mission("three", status=409)["error"] == "temporary_storage_pressure"
            low = change(tmp, min_temp_free_bytes=1, min_free_bytes=2**55)
            assert low["storage_pressure"]
            assert f.http("GET", "/v1/operations")["alerts"][0]["reason"] == "storage_pressure"
            assert f.mission("three", status=409)["error"] == "storage_pressure"
        with f.running():
            assert f.http("GET", "/v1/operations")["scheduler"]["revision"] == low["revision"]
            change(low, min_free_bytes=0)
            f.free("three")
            f.reach(f.mission("three"), "completed")


def test_overdue_watch_waits_for_space_and_runs_once(binary):
    with fixture(binary) as f:
        f.settings("[resources]\nmax_active=1\n")
        f.free("one")
        with f.running():
            config = request(f.sock, "configurations", dict(id="daily", mode="standing", recipe="one"), 201)
            watch = request(f.sock, "collections", dict(configuration_id="daily", revision=config["revision"],
                            idempotency_key="daily"), 202)
            scheduler = request(f.sock, "operations")["scheduler"]
            low = request(f.sock, "operations/limits", dict(
                revision=scheduler["revision"], limits=dict(scheduler["limits"], min_free_bytes=2**55)))
        # Set the inactive synthetic database clock without waiting for a cron interval.
        with contextlib.closing(sqlite3.connect(f.root / "state/watch-state.sqlite3")) as db, db:
            db.execute("UPDATE native_control SET value=json_set(value,'$.next_run_at',?) WHERE kind='collections' AND id=?",
                       (time.time() - 120, watch["id"]))
        with f.running():
            route = "operations/" + watch["id"]
            overdue = request(f.sock, route)
            assert overdue["run_count"] == 0 and overdue["alerts"][0]["reason"] == "watch_overdue"
            assert overdue["overdue_seconds"] >= 120
            request(f.sock, "operations/limits", dict(revision=low["revision"], limits=scheduler["limits"]))
            done = wait_until(lambda: request(f.sock, route), lambda report: report.get("phase") == "completed")
            assert not done["alerts"] and done["run_count"] == 1 and done["next_run_at"] > time.time()
        with f.running():
            assert request(f.sock, route)["run_count"] == 1


def test_queue_reserve_guarantees_watch_admission_with_bounded_pressure(binary):
    with fixture(binary) as f:
        f.settings("[jobs]\nmax_active_collections=1\nmax_queued=2\nreserved_watch_queue=1\n")
        with f.running():
            def watch(name, status):
                payload = dict(id="watch-" + name, recipe=name, mode="standing")
                recipe = request(f.sock, "configurations", payload, 201)
                return request(f.sock, "collections", dict(configuration_id=recipe["id"],
                               revision=recipe["revision"], idempotency_key="watch-" + name,
                               run_now=True), status)

            one = f.mission("one")
            f.began("one")
            two = f.mission("two")
            assert f.mission("three", status=409) == {"error": "queue_full"}
            ops = request(f.sock, "operations")
            assert ops["limits"]["reserved_watch_queue"] == 1
            assert "reserved_watch_capacity" in str(ops["alerts"])
            live = watch("three", 202)
            assert watch("two", 409) == {"error": "queue_full"}
            counts = request(f.sock, "operations")["metrics"]["runs"]
            assert counts["queued"] == 2 and counts["queued_watches"] == 1
            for name in f.names:
                f.free(name)
            f.reach(one, "completed")
            f.reach(two, "completed")
            path = f"collections/{live['id']}/runs/{live['active_run']}"
            wait_until(lambda: request(f.sock, path), lambda row: row["state"] == "completed")
            f.reach(f.mission("three"), "completed")


def test_operations_enforce_limits_drain_and_recover(binary):
    with fixture(binary) as f:
        f.settings("[jobs]\nmax_active_jobs = 3\nmax_active_per_source = 1\nmax_queued = 1\n")
        with f.running():
            one = f.mission("one")
            f.began("one")
            ops = f.http("GET", "/v1/operations")
            assert ops["active"][0]["collection"] == one["id"] and ops["resources"]["peak_rss_kib"] > 0
            two = f.mission("two")
            assert f.http("GET", "/v1/operations/" + two["id"])["waiting_for"] == "source_capacity"
            assert f.mission("three", status=409) == {"error": "queue_full"}
            assert f.http("POST", "/v1/operations/drain", {})["draining"]
            f.free("one")
            f.began("two")
            f.free("two")
            f.reach(two, "completed")
            state = f.http("GET", "/v1/operations/" + one["id"])
            assert state["requests_used"] > 0 and state["requests_left"] < 50 and state["items"] == 2, state
            assert "one.test" not in str(state)
        with f.running():
            assert f.http("GET", "/v1/operations")["draining"]
            assert f.mission("three", status=409) == {"error": "service_draining"}
            assert not f.http("POST", "/v1/operations/resume", {})["draining"]
            f.free("three")
            f.reach(f.mission("three"), "completed")


def test_missions_run_side_by_side_up_to_the_limit(binary):
    with fixture(binary) as f:
        f.settings("[jobs]\nmax_jobs = 3\nmax_active_jobs = 2\nshutdown_grace_seconds = 0.2\n")
        with f.running():
            missions = {}
            for name in f.names:
                missions[name] = f.mission(name)
                if name != "three":
                    f.began(name)
            time.sleep(1.2)
            health = f.http("GET", "/health")
            assert health["active"] == 2 and health["states"]["running"] == 2 and health["states"]["queued"] == 1, health
            assert not (f.root / "began-held-three").exists()
            assert f.mission("one", "one-too-many", 409) == {"error": "mission_capacity_exhausted"}
            f.free("two")
            f.reach(missions["two"], "completed")
            f.began("three")
            f.act(missions["two"], "forget")
            f.mission("two", "there-is-room-again", defer_initial_run=True, await_rounds=True)
            stopping = time.monotonic()
        assert time.monotonic() - stopping < 10
        with sqlite3.connect(f.root / "state/watch-state.sqlite3") as db:
            left = [state for state, in db.execute("SELECT json_extract(value,'$.state') FROM native_control WHERE kind LIKE 'runs:%'")]
        assert left == ["running", "running"], left  # cut short by the grace, not failed
        f.free("one")
        f.free("three")
        with f.running():  # without [recovery] they are picked up again by themselves
            for name in ("one", "three"):
                f.reach(missions[name], "completed")
                f.items(missions[name])


def test_source_availability_wait_survives_restart_and_leaves_capacity_free(binary):
    with fixture(binary) as f:
        f.settings("[jobs]\nmax_active_jobs = 1\n")
        f.free("one")
        f.free("two")
        with f.running(kill=True):
            recipe = dict(id="one", recipe="one", mode="mission", max_requests=10, max_seconds=10)
            for delay in (-1, 10000, 1.5, True):
                error = f.http("POST", "/v1/configurations",
                               dict(recipe, source_ready_delay_ms=delay), status=400)
                assert error["error"] == "invalid_source_ready_delay"
            recipe["source_ready_delay_ms"] = 3000
            config = f.http("POST", "/v1/configurations", recipe, status=201)
            body = dict(configuration_id="one", revision=config["revision"], idempotency_key="wait")
            job = f.http("POST", "/v1/collections", body, status=202)
            waiting = f.http("GET", "/v1/operations/" + job["id"])
            assert waiting["waiting_for"] == "source_availability"
            assert waiting["source_ready_at"] == job["source_ready_at"]
            assert abs(job["deadline"] - job["source_ready_at"] - 7) < 0.001
            other = f.mission("two")
            f.reach(other, "completed")
            assert f.items(other)
            assert not (f.root / "began-held-one").exists()
        with f.running():
            assert f.http("POST", "/v1/collections", body, status=202) == job
            completed = f.reach(job, "completed")
            assert completed["deadline"] == job["deadline"]
            run = f.http("GET", f"/v1/collections/{job['id']}/runs/0000000000000001")
            assert job["source_ready_at"] <= run["started_at"] < job["deadline"]
            f.items(job)


def test_dispatch_waits_for_the_whole_durable_start(binary):
    with fixture(binary) as f:
        f.settings("[jobs]\nmax_active_jobs = 1\n")
        with f.running(kill=True):
            first = f.mission("one")
            f.began("one")
            pending = [f.mission(name) for name in ("two", "three")]
            assert f.http("GET", "/health")["states"]["queued"] == 2
        state = f.root / "state/watch-state.sqlite3"
        with contextlib.closing(sqlite3.connect(state)) as db:
            db.executescript("""
                CREATE TRIGGER reject_last BEFORE UPDATE OF value ON native_control
                WHEN NEW.kind='collections' AND json_extract(OLD.value,'$.state')='queued'
                     AND json_extract(NEW.value,'$.state')='running'
                     AND (SELECT count(*) FROM native_control
                          WHERE kind='collections' AND json_extract(value,'$.state')='queued')=1
                BEGIN SELECT RAISE(ROLLBACK,'storage failure during dispatch'); END;
            """)
        f.settings("[jobs]\nmax_active_jobs = 3\n")
        f.free("one")
        with f.running() as proc:
            assert proc.wait(timeout=10) != 0
        with contextlib.closing(sqlite3.connect(state)) as db:
            for job in pending:
                row = db.execute(
                    "SELECT value FROM native_control WHERE kind=?", ("runs:" + job["id"],)
                ).fetchone()
                assert json.loads(row[0])["state"] == "queued"
                assert not db.execute(
                    "SELECT 1 FROM native_control WHERE kind='mission_requests' AND id=?", (job["id"],)
                ).fetchone()
            db.execute("DROP TRIGGER reject_last")
        for name in ("two", "three"):
            assert not (f.root / f"began-held-{name}").exists()
            f.free(name)
        with f.running():
            for job in [first, *pending]:
                f.reach(job, "completed")
                f.items(job)


def test_a_mission_cut_off_by_a_crash_waits_for_a_person(binary):
    with fixture(binary) as f:
        held = '[recovery]\non_restart = "hold"\nmax_attempts = 1\n'
        f.settings(held)
        with f.running(kill=True):
            mission = f.mission("one")
            f.began("one")
        with f.running(kill=True):
            job = f.http("GET", f"/v1/collections/{mission['id']}")
            assert job["state"] == "held" and job["recovery_hold"] == "manual_required"
            health = f.http("GET", "/health")
            assert health["states"]["held"] == 1 and health["recovery_holds"]["manual_required"] == 1
            (f.root / "began-held-one").unlink()
            time.sleep(1.2)
            assert not (f.root / "began-held-one").exists()
            assert f.act(mission, "recover")["recovery_attempts"] == 1
            f.began("one")
        with f.running():
            assert f.http("GET", f"/v1/collections/{mission['id']}")["recovery_hold"] == "attempts_exhausted"
            assert f.act(mission, "recover", 409, "second") == {"error": "attempts_exhausted"}
        with f.running("--egress", "elsewhere"):
            assert f.act(mission, "recover", 409, "changed") == {"error": "policy_changed"}
        f.free("one")
        f.settings(held.replace("max_attempts = 1", "max_attempts = 2"))
        with f.running():
            assert f.act(mission, "recover", key="third")["recovery_attempts"] == 2
            f.reach(mission, "completed")
        # The killed runs told nobody what they had delivered; the pages themselves are there once each.
        rows = [json.loads(line) for path in (f.root / "state/missions" / mission["id"]).rglob("*.items.jsonl.gz")
                for line in gzip.decompress(path.read_bytes()).splitlines()]
        assert sorted(row["url"] for row in rows) == ["https://one.test/held-one", "https://one.test/plain"]


def test_a_mission_cut_off_by_a_crash_goes_on_by_itself_a_limited_number_of_times(binary):
    with fixture(binary) as f:
        f.settings('[recovery]\non_restart = "continue"\nmax_attempts = 1\n')
        with f.running(kill=True):
            mission = f.mission("one")
            f.began("one")
        (f.root / "began-held-one").unlink()
        with f.running(kill=True):
            f.began("one")
            assert f.http("GET", "/health")["adoption_attempts"] == 1
        with f.running():
            assert f.http("GET", f"/v1/collections/{mission['id']}")["recovery_hold"] == "attempts_exhausted"


def delivery_file(path, queue, destination, schema):
    path.write_text(f'''schema = "ghimera.delivery-command/{schema}"
status_seconds = 0.05
[outbox]
schema = "ghimera.delivery-outbox/1"
directory = "{queue}"
{STORE}max_ack_bytes = 4096
max_attempt_records = 100
max_attempts = 5
max_claims_per_dispatch = 4
dispatch_concurrency = 2
delivery_timeout_seconds = 5.0
claim_seconds = 10.0
retry_delay_seconds = 0.1
[outbox.target]
{TARGET}{destination}[destination.target]
{TARGET}[worker]
schema = "ghimera.delivery-worker/2"
poll_seconds = 0.05
shutdown_grace_seconds = 5.0
retention = "prune_acknowledged"
max_prunes_per_cycle = 4
acknowledged_age_seconds = 0.0
''')


def test_delivery_backpressure_defers_standing_work_but_not_private_missions(binary):
    with fixture(binary) as f:
        config = f.root / "delivery.settings"
        store = f'[destination]\nschema = "ghimera.directory-delivery/1"\ndirectory = "{f.root / "results"}"\n{STORE}'
        delivery_file(config, f.root / "queue", store, 1)
        subprocess.run([binary, "delivery", "create", "--config", config], check=True, capture_output=True)
        f.settings("[jobs]\nmax_active_jobs=2\n[resources]\nmax_delivery_backlog=2\n")
        f.free("one")
        f.free("two")
        with f.running(queue=config):
            def watch(name):
                recipe = f.http("POST", "/v1/configurations", dict(id="watch-" + name, recipe=name, mode="standing"), status=201)
                return f.http("POST", "/v1/collections", dict(configuration_id="watch-" + name, revision=recipe["revision"],
                              idempotency_key="watch-" + name, run_now=True), status=202)
            def report():
                return f.http("GET", "/v1/operations")
            scheduler = report()["scheduler"]
            f.http("POST", "/v1/operations/limits", dict(revision=scheduler["revision"],
                   limits=dict(scheduler["limits"], max_delivery_backlog=1)))
            watch("one")
            held = wait_until(report, lambda x: x["delivery_queue"]["pending"] == 1)
            assert any(alert["reason"] == "delivery_backpressure" for alert in held["alerts"])
            second = watch("two")
            def progress():
                return f.http("GET", "/v1/operations/" + second["id"])
            wait_until(progress, lambda x: x.get("waiting_for") == "delivery_backpressure")
            f.reach(f.mission("one", "private"), "completed")
            assert progress()["waiting_for"] == "delivery_backpressure"
            sender = subprocess.Popen([binary, "delivery", "run", "--config", config], stdout=subprocess.DEVNULL)
            try:
                wait_until(report, lambda x: x["delivery_queue"]["acknowledged"] == 2)
            finally:
                sender.terminate()
                assert sender.wait(timeout=10) == 0
            assert report()["delivery_queue"]["pending"] == 0


def test_collected_files_cross_to_another_collector(binary):
    """run --delivery-queue here, `delivery run` over HTTP, and the api on the far side keeping them."""
    with fixture(binary) as f:
        near, far = f.root / "near.settings", f.root / "far.settings"
        store = f'[destination]\nschema = "ghimera.directory-delivery/1"\ndirectory = "{f.root / "results"}"\n{STORE}'
        delivery_file(far, f.root / "far-queue", store, 1)
        env = dict(os.environ, GHN_FIXTURE_TOKEN=TOKEN)

        def command(*args, code=0):
            done = subprocess.run([binary, *map(str, args)], capture_output=True, text=True, env=env, timeout=30)
            assert done.returncode == code and TOKEN not in done.stdout + done.stderr, (done.returncode, done.stdout, done.stderr)
            return [json.loads(line) for line in done.stdout.splitlines()]

        command("delivery", "create", "--config", far)
        f.settings(f'[delivery_destination]\nschema = "ghimera.directory-delivery/1"\ndirectory = "{f.root / "results"}"\n{STORE}[delivery_destination.target]\n{TARGET}')
        with f.running():
            delivery_file(near, f.root / "queue", f'''[destination]
schema = "ghimera.remote-delivery/1"
endpoint = "http://127.0.0.1:{f.port}/deliveries"
approved_addresses = ["127.0.0.1"]
allow_plaintext = true
allow_plaintext_credentials = true
authorization = "bearer"
credential_environment_variable = "GHN_FIXTURE_TOKEN"
timeout_seconds = 5.0
max_request_bytes = 1000000
max_response_bytes = 65536
max_header_bytes = 16384
''', 2)
            command("delivery", "create", "--config", near)
            f.free("two")
            common = ["--decisions", f.root / "decisions.toml", "--replay", f.root, "--worker", f"{sys.executable} {f.root / 'worker.py'}", f.root / "two.toml"]
            receipt, = command("run", "--state", f.root / "near", "--delivery-queue", near, *common)
            assert receipt["feed"]["written"] == 2 and receipt["feed"]["batches"][0]["store"] == "queue:far_side@1", receipt
            command("run", "--state", f.root / "near", "--delivery-queue", near, "--out", f.root / "x", *common, code=1)
            assert command("delivery", "status", "--config", near)[0]["pending"] == 1
            with (f.root / "status").open("w") as status:
                sender = subprocess.Popen([binary, "delivery", "run", "--config", str(near)], stdout=status, env=env)
            try:
                wait_until(lambda: (f.root / "status").read_text(), lambda text: '"pruned_items":1' in text)
            finally:
                sender.send_signal(signal.SIGTERM)
                assert sender.wait(timeout=10) == 0
            last = json.loads((f.root / "status").read_text().splitlines()[-1])
            assert last["phase"] == "stopped" and last["acknowledged_items"] == 1 and last["queue"]["retained_payload_bytes"] == 0, last
            f.http("PUT", "/deliveries/" + "0" * 64, b"{}", status=409)
        key, = receipt["feed"]["batches"][0]["keys"]
        assert command("delivery", "unpack", "--config", far, "--out", f.root / "files")[0]["written"] == 1
        body = (f.root / "files" / key["key"]).read_bytes()
        assert hashlib.sha256(body).hexdigest() == key["sha256"]


def test_named_secrets_must_be_there_before_anything_starts(binary):
    with fixture(binary) as f:
        f.settings()
        names = f.root / "names.json"
        names.write_text(json.dumps({"schema": "chimera.command-credentials/1", "completions": [
            {"endpoint": "http://127.0.0.1:1/v1", "environment_variable": "GHN_NOT_SET"}]}))
        command = [binary, "run", "--state", str(f.root / "state"), "--out", str(f.root / "out"), "--decisions", str(f.root / "decisions.toml"),
                   "--replay", str(f.root), "--credentials", str(names), str(f.root / "one.toml")]
        refused = subprocess.run(command, capture_output=True, text=True, timeout=10)
        assert refused.returncode == 1 and "GHN_NOT_SET" in refused.stdout, refused
        assert not (f.root / "state").exists()
        reasons = subprocess.run([binary, "refusals"], capture_output=True, text=True, timeout=10).stdout.splitlines()
        assert len(reasons) == 25 and json.loads(reasons[0])["reason"] == "robots_disallowed"


def toml(value):
    """A recipe that was kept as JSON, as inline tables; what is null is left out."""
    if isinstance(value, dict):
        return "{" + ", ".join(f"{key} = {toml(one)}" for key, one in value.items() if one is not None) + "}"
    if isinstance(value, list):
        return "[" + ", ".join(map(toml, value)) + "]"
    return json.dumps(value)


class Models(http.server.BaseHTTPRequestHandler):
    """A search engine that finds nothing and a model that plans, on loopback."""

    hold = None  # keeps the next plan waiting

    def log_message(self, *_):
        pass

    def do_GET(self):
        if self.path == "/notices":
            body = self.server.feed.encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/rss+xml")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path in ("/robots.txt", "/start"):
            body = ("User-agent: *\nAllow: /\n" if self.path == "/robots.txt" else self.server.page).encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain" if self.path == "/robots.txt" else "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.reply({"results": []})

    def do_POST(self):
        asked = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if "input" in asked:
            return self.reply({"object": "list", "model": asked["model"], "usage": {"prompt_tokens": 1, "total_tokens": 1},
                               "data": [{"object": "embedding", "index": i, "embedding": [1.0] + [0.0] * 3} for i in range(len(asked["input"]))]})
        assert self.headers["Authorization"] == "Bearer fixture-model-key"
        if self.server.hold is not None:
            self.server.waiting.set()
            self.server.hold.wait(20)
        task = json.loads(asked["messages"][-1]["content"])["task"]
        if task == "assessment":
            coverage = {"question_id": "q1", "status": "unresolved", "reason": "nothing read"}
            if hasattr(self.server, "assess"):
                coverage.update(self.server.assess(json.loads(asked["messages"][-1]["content"])))
            text = json.dumps({"coverage": [coverage]})
        else:
            text = json.dumps({"questions": [{"id": "q1", "text": "What happened?"}], "queries": [{"text": "what happened", "question_ids": ["q1"], "language": "en"}]})
        self.reply({"id": "x", "model": asked["model"], "usage": {"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2},
                    "choices": [{"index": 0, "message": {"role": "assistant", "content": text}, "finish_reason": "stop"}]})

    def reply(self, value):
        body = json.dumps(value).encode()
        with contextlib.suppress(OSError):
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)


def test_guided_site_and_content_preview(binary):
    with fixture(binary) as f:
        url = "https://one.test/start"
        cmd = [binary, "profiles", "init"]
        draft = json.loads(subprocess.check_output(cmd, input=f"one\n{url}\n\n\n".encode()))
        assert draft == json.loads(subprocess.check_output(cmd + ["one", url]))
        draft["templates"] = {"article": {"extraction": {"body": ["article"]}}}
        draft["sites"]["one"].update(template="article", comments={"row": ".post", "body": "p", "id_attribute": "data-id"})
        page = f.root / "article.html"
        page.write_text('<article>Report<a href="/more?key=protected">Next</a></article>'
                        '<div class="post" data-id="123"><p>Reply</p></div>')
        config = f.root / "draft.json"
        config.write_text(json.dumps(draft))
        trial = [binary, "try", config, "--profile", "monitor", "--json", "--page", f"{url}={page}"]
        data = json.loads(subprocess.check_output(trial))
        assert "protected" not in str(data) and data["links"][0]["url"] == "https://one.test/more"
        article, comment = data["items"]
        assert comment["root_id"] == article["item_id"] and comment["text"] == "Reply"
        draft["templates"]["article"]["hosts"] = ["other.test"]
        config.write_text(json.dumps(draft))
        assert subprocess.run(trial, capture_output=True).returncode != 0


def test_catalog_activation_preserves_running_work(binary):
    with fixture(binary) as f:
        f.settings()
        directory = f.root / "profiles"
        path = directory / "catalog.json"
        site = tomllib.loads(recipe("one"))["sites"][0]
        del site["site_id"]
        site["extraction"].update(body=[".old-layout"], selector_miss_limit=1)
        settings = {"schema": "ghimera.profiles/1", "defaults": {"max_items_per_run": 10},
                    "sites": {"first": site},
                    "profiles": {"monitor": {"mode": "standing", "record_source": "outlet_fetch",
                                             "schedule": "0 0 29 2 *", "sites": ["first"]}}}

        def preview():
            path.write_text(json.dumps(settings))
            return request(f.sock, "catalog/preview", {})

        def apply(review, status=200):
            return request(f.sock, "catalog/activate", {k: review[k] for k in ("base", "review")}, status)

        with f.running():
            directory.mkdir()
            settings["sites"]["listing"] = {"hosts": ["two.test"], "follow": ["/plain$"],
                                             "seeds": [{"kind": "list", "url": "https://two.test/plain"}]}
            settings["profiles"]["daily"] = dict(settings["profiles"]["monitor"], sites=["listing"])
            first = preview()
            assert first["base"] == "empty" and first["changes"]["monitor"] == "add"
            apply(first)
            apply(first, 409)
            original = first["profiles"]["monitor"]["revision"]
            watch = request(f.sock, "profiles/monitor/start", {
                "idempotency_key": "live", "revision": original, "run_now": True}, 202)
            f.began("one")
            uri = "collections/" + watch["id"]
            site["extraction"]["body"] = ["article"]
            revision = preview()
            assert revision["changes"]["monitor"] == "revise"
            site["seeds"][0]["url"] = "https://one.test/different"
            incompatible = preview()
            assert incompatible["changes"]["monitor"] == "backfill_required"
            apply(incompatible, 409)
            apply(revision, 409)
            site["seeds"][0]["url"] = "https://one.test/plain"
            apply(preview())
            assert request(f.sock, uri)["profile_revision"] == original
            f.free("one")
            current = wait_until(lambda: request(f.sock, uri), lambda row: "active_run" not in row)
            assert current["profile_revision"] == revision["profiles"]["monitor"]["revision"]
            assert request(f.sock, uri + "/runs")["items"][0]["revision"] == watch["revision"]
            run = uri + "/runs/0000000000000001"
            before = request(f.sock, run)
            state = request(f.sock, "operations/" + watch["id"])
            assert state["refusals"]["selectors_set_aside"] and "remedy" in state, state
            request(f.sock, uri + "/actions", {"action": "run_now", "idempotency_key": "second"}, 202)
            wait_until(lambda: request(f.sock, uri), lambda row: "active_run" not in row)
            corrected = request(f.sock, "operations/" + watch["id"])
            assert "selectors_set_aside" not in corrected["refusals"], corrected
            assert corrected["last_run"] == "0000000000000002"
            compact = "operations/" + watch["id"] + "/compact"
            estimate = request(f.sock, compact, {"keep": 1})
            assert estimate["eligible"] == 1 and estimate["bytes_saved"] > 0, estimate
            assert request(f.sock, compact, {"keep": 1, "apply": True})["bytes_saved"] == estimate["bytes_saved"]
            assert request(f.sock, compact, {"keep": 1})["eligible"] == 0
            assert request(f.sock, run) == before
            path.write_text('{"unreadable": "private_value"}')
            assert "private_value" not in str(request(f.sock, "catalog/preview", {}, 400))
            assert request(f.sock, "catalog")["drift"]
            assert request(f.sock, "profiles/monitor")["revision"] == current["profile_revision"]
            rollback = request(f.sock, "catalog/preview", {"restore": first["revision"]})
            request(f.sock, "catalog/rollback", {"restore": first["revision"], "base": rollback["base"],
                                                  "review": rollback["review"]})
            assert request(f.sock, uri)["profile_revision"] == original
        with f.running():
            assert request(f.sock, "catalog")["revision"] == first["revision"]
            assert len(request(f.sock, "catalog/history")["items"]) == 3
            settings["profiles"]["collect"] = {"mode": "mission", "sites": ["first"],
                                                "record_source": "outlet_fetch",
                                                "limits": {"max_seconds": 60, "max_requests": 8}}
            settings["sites"]["listing"]["enabled"] = False
            disabled = preview()
            assert disabled["changes"]["daily"] == "disable"
            apply(disabled)
            request(f.sock, "profiles/daily/start", {"idempotency_key": "stopped",
                    "revision": disabled["profiles"]["daily"]["revision"]}, 409)
            del settings["profiles"]["monitor"]
            apply(preview())
            assert request(f.sock, uri)["state"] == "stopped"
            request(f.sock, "profiles/monitor", status=404)
            request(f.sock, "collections", {"idempotency_key": "removed", "configuration_id": watch["configuration_id"],
                                             "revision": watch["revision"]}, 409)



def profile_demo(f, server, base):
    """One genuine change, two independent approvals, a crash and a fresh watch."""
    address = base.split("//")[1]
    base = base.replace("127.0.0.1", "localhost.localdomain")
    original = "<article><h1>Harbour</h1><p>The eastern port is open this morning.</p></article>"
    changed = original.replace("open", "closed for maintenance")
    changed += "<div class='comment' data-id='notice'><p>Reader response.</p></div>"
    page = f.root / "bodies/start"
    page.write_text(original)
    server.page = changed
    server.feed = (f'<rss version="2.0"><channel><title>Harbour notices</title><item><title>Dock bulletin</title>'
                   f'<link>{base}/start</link><description>Work at the eastern port began today.</description></item></channel></rss>')
    (f.root / "bodies/notices").write_text(server.feed)
    with (f.root / "index.jsonl").open("a") as responses:
        for path, name, mime in (("/notices", "notices", "application/rss+xml"), ("/start", "start", "text/html"), ("/robots.txt", "robots", "text/plain")):
            print(json.dumps({"url": base + path, "status": 200, "body": name,
                              "headers": {"content-type": mime}}), file=responses)
    with (f.root / "decisions.toml").open("a") as decisions:
        decisions.write('[[decision]]\nid="test"\nsources=["web_news"]\nhosts=["localhost.localdomain", "one.test", "two.test"]\ndecision="collect"\nrobots="obey"\n')
    folder = f.root / "recipes/profiles"
    folder.mkdir(parents=True)
    source = Path(__file__).parents[2] / "examples/profiles.toml"
    catalog = tomllib.loads(source.read_text())
    sites = catalog["sites"]
    sites["port"].update(hosts=["localhost.localdomain"], follow=["/start$"],
                         seeds=[{"kind": "item", "url": base + "/start"}, {"kind": "feed", "url": base + "/notices"}])
    sites["bulletins"] = {"hosts": ["one.test"], "render_html": True, "extraction": {"body": ["article"]},
                          "seeds": [{"kind": "item", "url": "https://one.test/held-one"}]}
    sites["other"] = {"hosts": ["two.test"], "seeds": [{"kind": "item", "url": "https://two.test/plain"}]}
    plans = catalog["profiles"]
    plans["monitor"].update(schedule="0 0 29 2 *", sites=["port", "other"])
    plans["promoted"] = dict(plans["monitor"], sites=["bulletins"])
    for reason in ("unapproved", "expired", "out_of_scope"):
        plans[reason] = dict(plans["collect"], sites=["other"], overrides={}, limits=dict(plans["collect"]["limits"]))
        rule = dict(catalog["triggers"]["collect"])
        if reason == "expired":
            rule["expires_at"] = 1
        if reason == "out_of_scope":
            rule["site"] = "other"
        catalog["triggers"][reason] = rule
    file = folder / "catalog.json"
    file.write_text(json.dumps(catalog))
    options = ("--specs", str(folder.parent), "--allow-sources", "outlet_fetch,web_news",
               "--test-server", address, "--test-server", f"[::1]:{server.server_port}")

    check = subprocess.run([
        f.binary, "preflight", "--decisions", str(f.root / "decisions.toml"),
        "--service", str(f.root / "service.settings"), "--worker", f"{sys.executable} {f.root / 'worker.py'}", *options], capture_output=True)
    assert check.returncode == 0, (check.stdout, check.stderr)
    checked = json.loads(check.stdout)
    assert checked["catalog"]["profiles"]["investigate"]["routes"]["port"]["abilities"] == ["comments"]

    def preview():
        return json.loads(subprocess.check_output([f.binary, "profiles", "api", str(f.sock), "/v1/profiles"]))

    def finished(watch):
        return wait_until(lambda: request(f.sock, "collections/" + watch["id"]), lambda item: "active_run" not in item)

    with f.running(*options, kill=True):
        initial = preview()
        for target, rule in initial["triggers"].items():
            assert rule["refusal"] == "disabled"
            catalog["triggers"][target]["enabled"] = True
            if target != "unapproved":
                catalog["triggers"][target]["approval"] = rule["required_approval"]

        def candidate():
            file.write_text(json.dumps(catalog))
            return request(f.sock, "catalog/preview", {})

        def activate(review):
            return request(f.sock, "catalog/activate", {"base": review["base"], "review": review["review"]})

        approved = candidate()
        assert approved["renew_approval"] == ["unapproved"]
        activate(approved)
        active = preview()
        assert {name: rule["refusal"] for name, rule in active["triggers"].items() if rule["refusal"]} == {
            "unapproved": "unapproved", "expired": "expired"}
        assert len(request(f.sock, "sites/port")["profiles"]) == 3
        start = {"revision": active["profiles"]["monitor"]["revision"], "idempotency_key": "go", "run_now": True}
        request(f.sock, "profiles/monitor/start", dict(start, revision="stale"), 409)
        watch = request(f.sock, "profiles/monitor/start", start, 202)
        assert request(f.sock, "profiles/monitor/start", start, 202) == watch
        finished(watch)
        assert not request(f.sock, "events")["items"]
        page.write_text(changed)
        server.waiting.clear()
        server.hold = threading.Event()
        queued = f.act(watch, "run_now")
        finished(watch)
        assert f.act(watch, "run_now") == queued
        decisions = wait_until(lambda: request(f.sock, "events")["items"],
                               lambda rows: len(rows) == 5 and all(row["state"] != "pending" for row in rows))
        assert len({row["observation"] for row in decisions}) == 1
        refused = [row for row in decisions if row["state"] == "refused"]
        assert {row["refusal"] for row in refused} == {"unapproved", "expired", "out_of_scope"}
        assert all("job_id" not in row for row in refused)
        events = [row for row in decisions if row["state"] == "launched"]
        assert len(events) == 2
        for row in events:
            assert row["version"] == 2 and row["state"] == "launched", row
            policy = request(f.sock, "events/" + row["id"])["policy"]
            assert policy["required_approval"] == row["authorization"] and row["content_sha256"]
            assert request(f.sock, "profile-runs/" + row["job_id"])["id"] == row["id"]
        jobs = {row["target"]: row["job_id"] for row in events}
        bounded, research = jobs["collect"], jobs["investigate"]
        f.began("one")
        assert server.waiting.wait(10)
        try:
            # The bounded mission has a held worker. The other pool is
            # simultaneously occupied by the authorized research request.
            report = request(f.sock, "operations")
            assert report["scheduler"]["active"] == 2
            assert [row["collection"] for row in report["active"]] == [bounded]
            assert f.http("GET", "/runs/" + research)["phase"] == "running"
        finally:
            server.hold.set()
            server.hold = None
        # A larger allowance changes only this template's approval. It cannot
        # enlarge the admitted mission or take authority from the other rule.
        budget = plans["collect"]["limits"]
        budget["max_requests"] += 1
        wider = candidate()
        assert set(wider["renew_approval"]) == {"collect", "unapproved"}
        activate(wider)
        assert preview()["triggers"]["collect"]["refusal"] == "unapproved"
        assert request(f.sock, "collections/" + bounded)["max_requests"] == budget["max_requests"] - 1
        budget["max_requests"] -= 1
        activate(candidate())
        assert preview()["triggers"]["collect"]["refusal"] == ""
        study = wait_until(lambda: f.http("GET", "/runs/" + research),
                           lambda job: job["phase"] in ("completed", "failed", "held"), timeout=45)
        assert study["phase"] == "completed", (study, (f.root / "research" / (research + ".log")).read_text())
        result = json.loads(verified_research_output(f, research, study))
        document, = [doc for doc in result["harvest"]["documents"] if doc["url"] == base + "/start"]
        feed, = [doc for doc in result["harvest"]["documents"] if doc["url"] == base + "/notices"]
        assert feed["extracted"]["source_feed"]["source_sha256"] == feed["sha256"]
        comment, = document["extracted"]["comments"]
        assert comment["text"] == "Reader response." and comment["source_sha256"] == document["sha256"]
    f.free("one")
    with f.running(*options):
        mission = f.reach({"id": bounded}, "completed")
        assert mission["recovery_attempts"] == 1 and mission["run_count"] == 1
        chain = request(f.sock, "operations/" + bounded)
        assert chain["event_id"] == request(f.sock, "profile-runs/" + bounded)["id"]
        assert chain["delivery"]["written"] >= 2 and chain["delivery"]["batches"], chain
        assert request(f.sock, "events")["items"] == decisions
        assert f.http("GET", "/runs/" + research) == study
        rows = [json.loads(line) for path in (f.root / "state/missions" / bounded).rglob("*.items.jsonl.gz")
                for line in gzip.decompress(path.read_bytes()).splitlines()]
        replies = [row for row in rows if row.get("thread", {}).get("root_id")]
        articles = [row for row in rows if not row.get("thread", {}).get("root_id")]
        assert sorted(row["url"] for row in articles) == sorted([base + "/start", "https://one.test/held-one"])
        parent, = [row for row in articles if row["url"] == base + "/start"]
        reply, = replies
        assert reply["thread"]["root_id"] == parent["item_id"] and reply["text"] == comment["text"]
        route = "collections/" + bounded
        run, = request(f.sock, route + "/runs")["items"]
        proof = {"run_id": run["id"], "url": "https://one.test/held-one"}
        request(f.sock, route + "/proposals", dict(proof, url="https://other.test/"), 403)
        assert request(f.sock, route + "/proposals", proof)["origin"] == "https://one.test"
        config = request(f.sock, "profiles/promoted/register", {"revision": active["profiles"]["promoted"]["revision"]}, 201)
        approval = dict(proof, configuration_id=config["id"], revision=config["revision"], idempotency_key="approve")
        promoted = request(f.sock, route + "/promotions", approval, 202)
        assert promoted["run_count"] == 0 and promoted["promoted_from"]["collection_id"] == bounded
        assert request(f.sock, route + "/promotions", approval, 202) == promoted
        token = {"authorization": events[0]["authorization"]}
        route = "triggers/" + events[0]["target"]
        assert request(f.sock, route + "/pause", token)["refusal"] == "paused"
        assert not request(f.sock, route + "/resume", token)["refusal"]

        for name in ("collect", "investigate"):
            body = {"revision": active["profiles"][name]["revision"], "idempotency_key": "manual"}
            start = [f.binary, "profiles", "api", str(f.sock), f"/v1/profiles/{name}/start", json.dumps(body)]
            job = json.loads(subprocess.check_output(start))
            assert json.loads(subprocess.check_output(start)) == job
            identifier = job["id"] if name == "collect" else job["run_id"]
            admission = request(f.sock, "profile-runs/" + identifier)
            assert admission["authorization"] == "operator" and identifier != jobs[name]
            if name == "collect":
                f.reach(job, "completed")
            else:
                wait_until(lambda: f.http("GET", "/runs/" + identifier), lambda result: result["phase"] == "completed", timeout=45)
        assert request(f.sock, "events")["items"] == decisions


@contextlib.contextmanager
def research_fixture(binary, *, research_jobs=10, research_pages=None):
    golden = json.loads((Path(__file__).parent / "fixtures/research_golden.json").read_text())["runs"]
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Models)
    server.hold, server.waiting = None, threading.Event()
    threading.Thread(target=server.serve_forever, daemon=True).start()
    with fixture(binary) as f, contextlib.closing(server.socket):
        base = f"http://127.0.0.1:{server.server_port}"
        plan = dict(golden[0]["recipe"], **{key: golden[1]["recipe"][key] for key in ("continuation", "research_recovery", "source_work")})
        (f.root / "runs").mkdir(mode=0o700)
        if research_pages is not None:
            plan["research"]["max_pages_per_round"] = research_pages
        plan["research"]["allowed_ports"].append(server.server_port)
        plan["research"]["content_types"].append("application/rss+xml")
        plan["source_feeds"] = json.loads((Path(__file__).parent / "fixtures/source_feeds.json").read_text())[0]["policy"]
        plan["journal"] = dict(plan["journal"], directory=str(f.root / "runs"))
        plan["search"] = dict(plan["search"], endpoint=base + "/search")
        plan["models"] = {role: dict(one, endpoint=base + "/v1/chat/completions", authorization="bearer", allow_plaintext_credentials=True) if isinstance(one, dict) else one
                          for role, one in plan["models"].items()}
        for encoder in ("encoder", "query_encoder"):
            if isinstance(plan["scoring"].get(encoder), dict):
                plan["scoring"][encoder] = dict(plan["scoring"][encoder], endpoint=base + "/v1/embeddings")
        (f.root / "research.recipe").write_text("".join(f"{key} = {toml(value)}\n" for key, value in plan.items() if value is not None))
        (f.root / "names.json").write_text(json.dumps({"schema": "chimera.command-credentials/1", "completions": [
            {"endpoint": base + "/v1/chat/completions", "environment_variable": "GHN_FIXTURE_MODEL"}]}))
        f.settings(f'''
[resources]
max_active = 3
reserved_research = 1
reserved_collection = 1
[recovery]
on_restart = "continue"
max_attempts = 2
[research]
schema = "ghimera.collection-service/2"
directory = "{f.root / "research"}"
max_jobs = {research_jobs}
max_active_jobs = 1
max_manifest_bytes = 65536
rounds_per_checkpoint = 1
handoff_retry_seconds = 1.0
max_handoff_attempts = 2
shutdown_grace_seconds = 0.2
[research.recovery]
schema = "ghimera.service-recovery/1"
on_restart = "adopt_acknowledged"
max_adoption_attempts = 2
[research.command]
schema = "ghimera.collector-command/2"
config_path = "{f.root / "research.recipe"}"
request_path = "/unused"
output_directory = "/unused"
run_id = "template"
max_input_bytes = 1000000
max_result_bytes = 50000000
bindings_path = "{f.root / "names.json"}"
[research.command.execution]
schema = "ghimera.command-execution/1"
operation = "run"
''')
        previous = os.environ.get("GHN_FIXTURE_MODEL")
        os.environ["GHN_FIXTURE_MODEL"] = "fixture-model-key"
        try:
            yield f, server, base
        finally:
            if previous is None:
                del os.environ["GHN_FIXTURE_MODEL"]
            else:
                os.environ["GHN_FIXTURE_MODEL"] = previous
            server.shutdown()


def verified_research_output(f, run_id, done):
    """Read the selected on-disk encoding independently of the collector."""
    archive = done["archive"]
    assert archive["run_id"] == run_id
    expected = archive["result_bytes"]
    assert 0 < expected <= 1 << 28
    folder = f.root / "research" / (run_id + ".output")
    plain, packed = folder / "result.json", folder / "result.json.gz"
    compressed = os.environ.get("GHIMERA_RESULT_STORAGE", "plain") == "gzip"
    path, unused = (packed, plain) if compressed else (plain, packed)
    assert path.is_file() and not path.is_symlink() and not os.path.lexists(unused)
    with (gzip.open(path, "rb") if compressed else path.open("rb")) as stream:
        result = stream.read(expected + 1)
    assert len(result) == expected
    assert hashlib.sha256(result).hexdigest() == archive["result_sha256"]
    assert b"fixture-model-key" not in result
    return result


def test_research_questions_run_as_processes_of_their_own(binary):
    with research_fixture(binary) as (f, server, base):
        def job(run_id, phase):
            found = wait_until(lambda: f.http("GET", "/runs/" + run_id), lambda one: one["phase"] in (phase, "failed"))
            assert found["phase"] == phase, (found, (f.root / "research" / (run_id + ".log")).read_text())
            return found

        with f.running() as proc:
            first = f.http("POST", "/runs", {"intent": "What happened?", "languages": ["en"]}, status=202)["run_id"]
            done = job(first, "completed")
            assert done["archive"]["status"] == "partial" and done["checkpoint"]["completed_rounds"] >= 1, done
            verified_research_output(f, first, done)
            health = f.http("GET", "/health")
            assert health["research"]["states"]["completed"] == 1 and "states" in health
            assert f.http("GET", "/manifest")["research"]["service"]["max_jobs"] == 10
            f.http("GET", "/runs/" + first, token="another", status=401)

            server.hold = threading.Event()
            second = f.http("POST", "/runs", {"intent": "And then?"}, status=202)["run_id"]
            assert server.waiting.wait(10)
            child = subprocess.check_output(["pgrep", "-P", str(proc.pid), "-f", second], text=True).strip()
            assert child.isdecimal()
            proc.kill()  # the run's own process goes with it, in the middle of a call
            proc.wait(timeout=5)
        wait_until(lambda: subprocess.run(["pgrep", "-f", second], capture_output=True).returncode, lambda code: code == 1)
        server.hold.set()
        server.hold = None
        with f.running():
            held = job(second, "held")
            assert held["recovery_hold"] == "not_admissible", held  # nobody knows what became of that call
            assert f.http("POST", f"/runs/{second}/cancel")["phase"] == "cancelled"
        profile_demo(f, server, base)


def test_research_worker_commands_are_bounded_and_bound_to_the_run(binary):
    # Refuse a mismatched or oversized input before looking up a recipe.
    cmd = [binary, "research", "--job-stdin", "selected", "--max-job-bytes"]
    for text, limit, reason in (
        (b'{"run_id":"other"}', 50, b"different run ID"),
        (b'{"run_id":"selected"}', 20, b"byte limit"),
        (b"x" * 4097, 4097, b"byte limit"),
    ):
        got = subprocess.run([*cmd, str(limit)], input=text, capture_output=True, timeout=10)
        assert got.returncode == 2 and reason in got.stderr, got
    for long_paths in (False, True):
        with research_fixture(binary) as (f, _, _):
            if long_paths:
                # Both paths individually fit Linux limits. Together they exceed PIPE_BUF.
                nested = f.root.joinpath(*["dir" + "a" * 127] * 16)
                nested.mkdir(parents=True)
                settings = f.root / "service.settings"
                text = settings.read_text()
                for name in ("research.recipe", "names.json"):
                    (f.root / name).rename(nested / name)
                    text = text.replace(str(f.root / name), str(nested / name))
                settings.write_text(text)
            with f.running():
                run = f.http("POST", "/runs", {"intent": "What happened?"}, status=202)["run_id"]
                done = wait_until(lambda: f.http("GET", "/runs/" + run),
                                  lambda one: one["phase"] == "completed", timeout=45)
                assert done["handoff_attempts"] == 1 and done["archive"]["run_id"] == run
                command = f.root / "research" / (run + ".job")
                assert command.exists() == long_paths
                if long_paths:
                    assert command.stat().st_size > 4096 and json.loads(command.read_bytes())["run_id"] == run
            with f.running():
                assert f.http("GET", "/runs/" + run) == done


def test_pinned_reader_defers_new_work_and_allows_replay(binary):
    with fixture(binary) as f:
        f.settings()
        f.free("one")
        f.free("two")
        path = f.root / "state/watch-state.sqlite3"
        with f.running():
            first = f.mission("one")
            f.reach(first, "completed")
            with contextlib.closing(sqlite3.connect(path)) as reader, contextlib.closing(sqlite3.connect(path)) as writer:
                assert reader.execute("PRAGMA page_size").fetchone() == (512,)
                reader.executescript("BEGIN; SELECT * FROM requests;")
                # Commit a burst from an independent connection behind a long-lived reader.
                writer.executescript("CREATE TABLE burst(payload BLOB); INSERT INTO burst VALUES(zeroblob(8388608));")
                report = f.http("GET", "/v1/operations")
                usage = report["journal"]
                assert usage["bytes"] >= usage["pressure_bytes"] and usage["held"]
                assert "checkpoint_pressure" in {a["reason"] for a in report["alerts"]}
                assert f.mission("one") == first
                assert f.mission("two", status=409) == {"error": "checkpoint_pressure"}
                assert not (f.root / "began-held-two").exists()
                reader.rollback()
                assert not f.http("GET", "/v1/operations")["journal"]["held"]
                second = f.mission("two")
                f.reach(second, "completed")
                assert f.http("GET", "/v1/operations")["journal"]["bytes"] < usage["pressure_bytes"]
        with f.running():
            assert f.mission("two") == second
            assert f.http("GET", "/health")["states"]["completed"] == 2


if __name__ == "__main__":
    for name, test in list(globals().items()):
        if name.startswith("test_") and callable(test):
            test(sys.argv[1])
            print("ok  ", name, flush=True)
