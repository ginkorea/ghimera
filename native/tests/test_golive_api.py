"""golive through a running `api`: made-up pages, services this file starts itself, nothing on the network."""

import contextlib
import http.server
import json
import os
import signal
import socketserver
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import test_watch_command as watch_command  # noqa: E402
from control_fixtures import UnixConnection, request, service, wait_until  # noqa: E402
from test_watch_command import DECISIONS, bench, settled  # noqa: E402


class Desk:
    """A folder with one live-to-be config beside it, and what a person types."""

    def __init__(self, b, source="outlet_fetch", reload=True, more=()):
        self.b, self.sock, self.live = b, b.root / "api.sock", b.root / "decisions.toml"
        self.command = [BINARY, "api", "--socket", str(self.sock), "--specs", str(b.root / "specs"), *map(str, b.options()),
                        "--allow-sources", source, *(["--reload-decisions"] if reload else []), *more]
        self.leave = b.root / "leave.toml"
        self.leave.write_text(DECISIONS.format(id="new", hosts='"new.test"'))
        b.page("https://new.test/a", "<h1>New</h1><article>" + "Text of new. " * 20 + "</article>")

    def config(self, name="fresh", **settings):
        live = self.b.root / f"specs/{name}.toml"  # where Bench writes; the file of a live watch stays
        held = live.read_text() if live.exists() else None
        file = self.b.watch(name, **{"host": "new.test", **settings}).rename(self.b.root / f"{name}.toml")
        if held is not None:
            live.write_text(held)
        return file

    def place(self, api=None):
        return ["--specs", self.b.root / "specs", "--decisions", self.live, "--api", api or self.sock]

    def golive(self, *args, code=0, api=None, env=None, pages=True):
        trial = [] if "--undo" in args or not pages else ["--replay", self.b.root]
        done = subprocess.run([BINARY, "golive", *map(str, [*args, *trial, *self.place(api)])], capture_output=True, text=True,
                              timeout=60, env=dict(os.environ, **env or {}))
        assert done.returncode == code, (done.returncode, done.stdout, done.stderr)
        return done.stdout

    def held(self):
        """Every standing watch of the service that is not stopped, by its watch_id."""
        names = {row["id"]: row["watch_id"] for row in request(self.sock, "configurations")["items"]}
        return {names[row["configuration_id"]]: row for row in request(self.sock, "collections")["items"] if row["state"] != "stopped"}

    def files(self):
        return {path.name: path.read_text() for path in [*(self.b.root / "specs").glob("*.toml"), self.live]}

    def digest(self, file):
        return self.b.call("check", file)[0]["sha256"]

    def run_now(self, name):
        route = f"collections/{self.held()[name]['id']}"
        run = request(self.sock, route + "/actions", {"action": "run_now", "idempotency_key": str(time.time())}, 202)
        return f"{route}/runs/{run['id']}"


@contextlib.contextmanager
def held_page(b, name="held"):
    """A page whose reader waits until the test lets it have the text."""
    url = f"https://new.test/{name}"
    b.page(url, "")
    body = b.root / "bodies" / b.pages[url]["body"]
    body.unlink()
    os.mkfifo(body, 0o600)

    def writer():
        try:
            return os.fdopen(os.open(body, os.O_WRONLY | os.O_NONBLOCK), "wb")
        except OSError:
            return None

    yield lambda: wait_until(writer, bool)


@contextlib.contextmanager
def in_front(sock, front, answer):
    """The service seen through another socket; `answer(method, path, body)` may reply in its place."""
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def do_GET(self):
            body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
            reply = answer(self.command, self.path, json.loads(body or b"null"))
            if reply is None:
                with contextlib.closing(UnixConnection(sock)) as conn:
                    conn.request(self.command, self.path, body or None)
                    got = conn.getresponse()
                    reply = got.status, json.load(got)
            text = json.dumps(reply[1]).encode()
            self.send_response(reply[0])
            self.send_header("Content-Length", str(len(text)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(text)

        do_POST = do_GET

        def log_message(self, *_):
            pass

        def address_string(self):
            return "test"

    with socketserver.ThreadingUnixStreamServer(str(front), Handler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            yield
        finally:
            server.shutdown()


def test_a_new_site_goes_live_in_a_running_api_and_is_taken_out_again():
    with bench() as b:
        desk = Desk(b)
        file, before = desk.config(schedule="0 0 29 2 *"), desk.files()
        with service(desk.command, desk.sock) as proc:
            for more in (["--dry-run"], []):
                said = desk.golive(file, "--decision", desk.leave, *more)
                assert "Would register it with the running service" in said and "Nothing was changed" in said, said
                assert "Once it is live, first read: " in said and "02-29 00:00 UTC, in about" in said, said
                assert ("Tried on" in said) == (not more)
                assert desk.files() == before and not desk.held() and not request(desk.sock, "configurations")["items"]
            said = desk.golive(file, "--decision", desk.leave, "--yes")
            row = desk.held()["fresh"]
            assert row["spec_sha256"] == desk.digest(file) and row["state"] == "active" and row["id"] in said, said
            when = time.strftime("%Y-%m-%d %H:%M UTC", time.gmtime(row["next_run_at"]))
            assert f"First read: {when}" in said and "was not stopped, restarted or signalled" in said, said
            assert "Nothing to do" in desk.golive(file, "--yes")
            # The new decision reaches the service with no restart: the site is read, not refused.
            receipt = settled(desk.sock, desk.run_now("fresh"))
            assert receipt["items_new"] == 1 and not receipt["refusals"], receipt

            assert "Name it with --api" in subprocess.run([BINARY, "golive", "--undo", "fresh", *map(str, desk.place()[:4])],
                                                          capture_output=True, text=True).stdout
            assert "Would take it out of the running service" in desk.golive("--undo", "fresh") and desk.held()
            assert "Took it out of the running service" in desk.golive("--undo", "fresh", "--yes")
            assert desk.files() == before and not desk.held()
            desk.golive("--undo", "fresh", "--yes", code=1)
            desk.golive(file, "--decision", desk.leave, "--yes")  # and in again
            assert desk.held()["fresh"]["id"] != row["id"] and proc.poll() is None


def test_a_live_watch_changes_when_its_run_is_over_and_not_before():
    with bench() as b, held_page(b) as reader:
        desk = Desk(b)
        first, second = desk.config(path="/held"), desk.config("later", path="/held", schedule="0 0 1 1 *")
        second.write_text(second.read_text().replace("later", "fresh"))
        with service(desk.command, desk.sock) as proc:
            desk.golive(first, "--decision", desk.leave, "--yes", "--anyway", "--page", f"https://new.test/held={b.root / 'leave.toml'}", pages=False)
            old, files = desk.held()["fresh"], desk.files()
            assert "--replace fresh" in desk.golive(second, "--yes", "--anyway", code=1, pages=False)
            change = [second, "--yes", "--replace", "fresh", "--anyway", "--page", f"https://new.test/held={b.root / 'leave.toml'}"]
            run = desk.run_now("fresh")
            with reader() as page:
                said = desk.golive(*change, "--wait", "1", code=1, pages=False)
                assert "still in progress after 1 seconds" in said and "back at the version from before" in said, said
                assert "The files are as they were before" in said and desk.files() == files
                assert desk.held()["fresh"]["id"] == old["id"] and desk.held()["fresh"]["state"] == "active"

                waiting = subprocess.Popen([BINARY, "golive", *map(str, [*change, *desk.place()])], stdout=subprocess.PIPE, text=True)
                wait_until(lambda: desk.held()["fresh"]["state"], lambda state: state == "paused")
                waiting.send_signal(signal.SIGINT)
                said, _ = waiting.communicate(timeout=20)
                assert waiting.returncode == 1 and "Stopped as you asked" in said, said
                assert desk.files() == files and desk.held()["fresh"]["state"] == "active"

                waiting = subprocess.Popen([BINARY, "golive", *map(str, [*change, *desk.place()])], stdout=subprocess.PIPE, text=True)
                wait_until(lambda: desk.held()["fresh"]["state"], lambda state: state == "paused")
                page.write(b"<article>Held page</article>")
            said, _ = waiting.communicate(timeout=20)
            assert waiting.returncode == 0 and "reads the new version now" in said and "Waiting for it to end" in said, said
            assert settled(desk.sock, run)["items_new"] == 1  # the run was left to finish
            new = desk.held()["fresh"]
            assert new["id"] != old["id"] and new["spec_sha256"] == desk.digest(second) and new["state"] == "active"

            assert "Handed the version from before back" in desk.golive("--undo", "fresh", "--yes")
            assert desk.held()["fresh"]["spec_sha256"] == desk.digest(first) and desk.files() == files
            assert proc.poll() is None


def test_a_paused_watch_is_changed_and_stays_paused():
    with bench() as b:
        desk = Desk(b)
        first, second = desk.config(), desk.config("later", schedule="0 0 1 1 *")
        second.write_text(second.read_text().replace("later", "fresh"))
        with service(desk.command, desk.sock):
            desk.golive(first, "--decision", desk.leave, "--yes")
            route = f"collections/{desk.held()['fresh']['id']}/actions"
            request(desk.sock, route, {"action": "pause", "idempotency_key": "rest"}, 202)
            assert "It is paused in the running service" in desk.golive(first, "--yes")
            assert "stays so" in desk.golive(second, "--yes", "--replace", "fresh")
            assert desk.held()["fresh"]["state"] == "paused" and desk.held()["fresh"]["spec_sha256"] == desk.digest(second)
            desk.golive("--undo", "fresh", "--yes")
            assert desk.held()["fresh"]["state"] == "paused" and desk.held()["fresh"]["spec_sha256"] == desk.digest(first)


def test_sites_of_a_watch_the_service_has_had_need_a_new_name():
    with bench() as b:
        desk = Desk(b)
        first = desk.config()
        b.page("https://new.test/b", "<h1>B</h1><article>" + "Other text. " * 20 + "</article>")
        with service(desk.command, desk.sock):
            desk.golive(first, "--decision", desk.leave, "--yes")
            files, row = desk.files(), desk.held()["fresh"]
            changed = desk.config(path="/b")
            for more in (["--dry-run"], ["--yes"]):
                assert "Give this config a new watch_id" in desk.golive(changed, "--replace", "fresh", *more, code=1)
            # With no trace of the version the service runs, only the service can tell; what was written is taken back.
            (b.root / "specs/.golive/fresh.json").unlink()
            (b.root / "specs/fresh.toml").write_text(changed.read_text().replace('title = "fresh"', 'title = "By hand"'))
            files["fresh.toml"] = (b.root / "specs/fresh.toml").read_text()
            said = desk.golive(changed, "--replace", "fresh", "--yes", code=1)
            assert "Give this config a new watch_id" in said and "The files are as they were before" in said, said
            assert desk.files() == files and desk.held()["fresh"] == row


def test_a_service_that_reads_its_decisions_once_is_told_apart():
    with bench() as b:
        desk = Desk(b, reload=False)
        file, before = desk.config(), desk.files()
        known, again = desk.config("known", host="one.test"), desk.config("again", host="two.test")
        with service(desk.command, desk.sock):
            for more in (["--dry-run"], ["--yes"]):
                said = desk.golive(file, "--decision", desk.leave, *more, code=1)
                assert "without --reload-decisions" in said and "golive does not restart it" in said, said
            assert desk.files() == before and not desk.held()
            desk.golive(known, "--yes")  # a site whose decision it has read
            assert settled(desk.sock, desk.run_now("known"))["items_new"] == 1
            desk.live.write_text(desk.live.read_text().replace("fixture", "changed"))
            assert "changed since then" in desk.golive(again, "--yes", code=1)


def test_a_service_started_with_other_files_or_sources_is_refused():
    with bench() as b:
        desk = Desk(b, source="calendar")
        file, before = desk.config(), desk.files()
        (b.root / "elsewhere").mkdir()
        (b.root / "two.toml").write_text(DECISIONS.format(id="two", hosts='"far.test"'))
        with service(desk.command, desk.sock):
            assert "--allow-sources" in desk.golive(file, "--decision", desk.leave, "--yes", code=1)
            assert "Name exactly these" in desk.golive(file, "--decision", desk.leave, "--decisions", b.root / "two.toml", "--yes", code=1)
            wrong = subprocess.run([BINARY, "golive", str(file), "--specs", str(b.root / "elsewhere"), "--decisions", str(desk.live), "--api", str(desk.sock),
                                    "--decision", str(desk.leave), "--dry-run"], capture_output=True, text=True)
            assert wrong.returncode == 1 and "Name that one with --specs" in wrong.stdout, wrong
            assert desk.files() == before and not request(desk.sock, "configurations")["items"]
        assert "is not a socket" in desk.golive(file, "--decision", desk.leave, "--yes", code=1)


def test_what_the_service_refuses_half_way_is_put_back():
    with bench() as b:
        desk = Desk(b)
        file, before, front = desk.config(), desk.files(), b.root / "front.sock"
        failing, seen = set(), []

        def answer(method, path, body):
            seen.append((method, path))
            if path == "/manifest":
                return 404, {"error": "unknown_route"}  # as an older service, like the one that runs today
            if method == "POST" and path in failing:
                failing.clear()
                return 500, {"error": "internal_error"}
            return None

        with service(desk.command, desk.sock), in_front(desk.sock, front, answer):
            said = desk.golive(file, "--decision", desk.leave, "--dry-run", api=front)
            assert "Check by hand that the running service was started with" in said and {m for m, _ in seen} == {"GET"}, said
            for step in ("/v1/configurations", "/v1/collections"):
                failing.add(step)
                said = desk.golive(file, "--decision", desk.leave, "--yes", code=1, api=front)
                assert "refused: internal_error" in said and "The files are as they were before" in said, said
                assert desk.files() == before and not desk.held()
            desk.golive(file, "--decision", desk.leave, "--yes", api=front)
            files, row = desk.files(), desk.held()["fresh"]
            later = desk.config(schedule="0 0 1 1 *")
            failing.add("/v1/collections")  # after the old one was stopped
            said = desk.golive(later, "--yes", "--replace", "fresh", code=1, api=front)
            assert "back at the version from before" in said and desk.files() == files, said
            back = desk.held()["fresh"]
            assert (back["spec_sha256"], back["state"]) == (row["spec_sha256"], "active")


def test_golive_goes_on_where_an_earlier_one_was_cut_short():
    with bench() as b, held_page(b) as reader:
        desk = Desk(b)
        first = desk.config(path="/held")
        trial = ["--anyway", "--page", f"https://new.test/held={b.root / 'leave.toml'}"]
        with service(desk.command, desk.sock):
            desk.golive(first, "--decision", desk.leave, "--yes", *trial, pages=False)
            files, later = desk.files(), desk.config(path="/held", schedule="0 0 1 1 *")
            desk.run_now("fresh")
            change = [later, "--yes", "--replace", "fresh", *trial]
            with reader() as page:
                cut = subprocess.Popen([BINARY, "golive", *map(str, [*change, *desk.place()])], stdout=subprocess.PIPE)
                wait_until(lambda: desk.held()["fresh"]["state"], lambda state: state == "paused")
                cut.kill()
                cut.communicate()
                page.write(b"<article>Held page</article>")
            desk.golive(*change, pages=False)
            row = desk.held()["fresh"]
            assert row["state"] == "active" and row["spec_sha256"] == desk.digest(later)  # it was golive that had paused it
            desk.golive("--undo", "fresh", "--yes")
            assert desk.files() == files and desk.held()["fresh"]["state"] == "active"


def test_a_config_put_into_the_folder_by_hand_is_handed_over_and_taken_back():
    with bench() as b:
        desk = Desk(b)
        file = desk.config(host="one.test")
        (b.root / "specs/fresh.toml").write_text(file.read_text())
        files = desk.files()
        with service(desk.command, desk.sock):
            desk.golive(file, "--yes")
            assert desk.held()["fresh"]["spec_sha256"] == desk.digest(file)
            desk.golive("--undo", "fresh", "--yes")
            assert not desk.held() and desk.files() == files


def test_a_watch_registered_by_hand_goes_on_when_its_files_are_put_in_place():
    with bench() as b:
        desk = Desk(b)
        file, installed = desk.config(host="one.test"), b.root / "specs/fresh.toml"
        installed.write_text(file.read_text())
        with service(desk.command, desk.sock):
            watch_command.standing(desk.sock, "fresh")
            installed.unlink()
            files, row = desk.files(), desk.held()["fresh"]
            assert "has this version already" in desk.golive(file, "--yes") and installed.exists()
            assert desk.held()["fresh"] == row
            desk.golive("--undo", "fresh", "--yes")
            assert desk.held()["fresh"] == row and desk.files() == files


def test_the_port_takes_its_token_from_a_named_variable():
    with bench() as b:
        settings, log = b.root / "service.settings", b.root / "log"
        settings.write_text('schema = "ghimera.native-service/1"\nport = 0\ncredential_environment_variable = "GHN_FIXTURE_TOKEN"\n')
        desk = Desk(b, more=["--service", str(settings)])
        file = desk.config()
        with log.open("w") as out:
            proc = subprocess.Popen(desk.command, stdout=out, env=dict(os.environ, GHN_FIXTURE_TOKEN="fixture-owner"))
        try:
            port = json.loads(wait_until(log.read_text, lambda text: "\n" in text))["address"][1]
            url, take = f"http://127.0.0.1:{port}", [file, "--decision", desk.leave, "--yes"]
            assert "--api-token" in desk.golive(*take, api=url, code=1)
            token = ["--api-token", "GHN_FIXTURE_TOKEN"]
            assert "no credential in $GHN_FIXTURE_TOKEN" in desk.golive(*take, *token, api=url, code=1)
            assert "does not accept the token" in desk.golive(*take, *token, api=url, env={"GHN_FIXTURE_TOKEN": "wrong"}, code=1)
            right = {"GHN_FIXTURE_TOKEN": "fixture-owner"}
            said = desk.golive(*take, *token, api=url, env=right)
            assert "fixture-owner" not in said and f"--api {url} --api-token GHN_FIXTURE_TOKEN --yes" in said, said
            assert desk.held()["fresh"]["state"] == "active" and "fixture-owner" not in (b.root / "specs/.golive/fresh.json").read_text()
            desk.golive("--undo", "fresh", "--yes", *token, api=url, env=right)
            assert not desk.held()
            assert "not a loopback or private address" in desk.golive(*take, *token, api="http://203.0.113.7:80", env=right, code=1)
        finally:
            proc.terminate()
            assert proc.wait(timeout=20) == 0


def outlets(*names, schedule="0 0 29 2 *"):
    return f'''schema = "ghimera.watch/2"
watch_id = "web"
title = "Made-up outlets"
record_source = "web_news"
schedule = "{schedule}"
publisher_articles = true
''' + "".join(f'[[sites]]\nsite_id = "{name}"\nhosts = ["{name}.test"]\nseeds = [{{url = "https://{name}.test/feed", kind = "feed"}}]\n' for name in names)


def test_an_outlet_joins_a_live_outlet_watch_without_a_pause():
    with bench() as b:
        desk = Desk(b, source="web_news")
        for name in ("one", "new"):
            b.page(f"https://{name}.test/feed", f"<rss><channel><item><link>/{name}</link></item></channel></rss>", "application/rss+xml")
            b.page(f"https://{name}.test/{name}", "<article><p>" + f"News of {name}, made up for this test. " * 8 + "</p></article>")
        file = b.root / "web.toml"
        with service(desk.command, desk.sock):
            file.write_text(outlets("one"))
            desk.golive(file, "--yes")
            first, files = desk.held()["web"], desk.files()
            file.write_text(outlets("one", "new", schedule="0 0 1 1 *"))
            both = [file, "--decision", desk.leave, "--yes", "--replace", "web"]
            assert "Change the outlets first" in desk.golive(*both, code=1) and desk.files() == files
            file.write_text(outlets("one", "new"))
            desk.golive(*both)
            now = desk.held()["web"]
            assert now["id"] == first["id"] and now["spec_sha256"] == desk.digest(file) != first["spec_sha256"]
            assert settled(desk.sock, desk.run_now("web"))["items_new"] == 2
            desk.golive("--undo", "web", "--yes")
            now = desk.held()["web"]
            assert (now["id"], now["spec_sha256"]) == (first["id"], first["spec_sha256"]) and desk.files() == files


if __name__ == "__main__":
    BINARY = watch_command.BINARY = sys.argv[1]
    for name, test in list(globals().items()):
        if name.startswith("test_") and callable(test) and (len(sys.argv) < 3 or sys.argv[2] in name):
            test()
            print("ok  ", name, flush=True)
