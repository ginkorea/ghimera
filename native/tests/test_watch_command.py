"""What the older watch command did, from the built program, on synthetic replay traffic only."""

import contextlib
import gzip
import importlib.util
import json
import os
import re
import signal
import sqlite3
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from control_fixtures import request, service, wait_until  # noqa: E402

DECISIONS = '''schema = "ghimera.decisions/1"
[[decision]]
id = "{id}"
sources = ["*"]
hosts = [{hosts}]
decision = "collect"
robots = "obey"
'''


class Bench:
    def __init__(self, root):
        self.root, self.pages = Path(root), {}
        (self.root / "bodies").mkdir()
        (self.root / "specs").mkdir()
        for host in ("one.test", "two.test", "new.test"):
            self.page(f"https://{host}/robots.txt", "User-agent: *\nAllow: /\n", "text/plain")
        self.decide("fixture", "one.test", "two.test")

    def page(self, url, body, kind="text/html"):
        name = re.sub(r"\W", "_", url)
        (self.root / "bodies" / name).write_text(body)
        self.pages[url] = {"url": url, "status": 200, "headers": {"content-type": kind}, "body": name}
        (self.root / "index.jsonl").write_text("".join(json.dumps(p) + "\n" for p in self.pages.values()))

    def decide(self, name, *hosts):
        (self.root / "decisions.toml").write_text(
            DECISIONS.format(id=name, hosts=", ".join(f'"{h}"' for h in hosts)))

    def watch(self, name, host="one.test", source="outlet_fetch", schedule="0 0 29 2 *", path="/a", extra="", schema=1):
        url = f"https://{host}{path}"
        if url not in self.pages:
            self.page(url, f"<h1>{name}</h1><article>Text of {name}</article>")
        file = self.root / "specs" / f"{name}.toml"
        file.write_text(f'''schema = "ghimera.watch/{schema}"
watch_id = "{name}"
title = "{name}"
record_source = "{source}"
schedule = "{schedule}"
[[sites]]
site_id = "{name}.site"
hosts = ["{host}"]
seeds = [{{ url = "{url}", kind = "item" }}]
{extra}''')
        return file

    def options(self, state="state"):
        return ["--state", self.root / state, "--out", self.root / "out", "--replay", self.root,
                "--decisions", self.root / "decisions.toml"]

    def call(self, command, *args, code=0):
        done = subprocess.run([BINARY, command, *map(str, args)], capture_output=True, text=True, timeout=60)
        assert done.returncode == code, (done.returncode, done.stdout, done.stderr)
        return [json.loads(line) for line in done.stdout.splitlines()]

    def delivered(self):
        return [json.loads(line) for path in sorted((self.root / "out").rglob("*.items.jsonl.gz"))
                for line in gzip.decompress(path.read_bytes()).splitlines()]


@contextlib.contextmanager
def bench():
    with tempfile.TemporaryDirectory(prefix="ghn-") as root:
        yield Bench(root)


def test_check_and_try_explain_ability_failures_before_acquisition():
    with bench() as b:
        for names, reason in [
            ('"comments"', "comment mapping"),
            ('"pictures"', "media.capture"),
            ('"revisit"', "revisit_after_seconds"),
            ('"other"', "unknown ability"),
            ('"pictures", "pictures"', "duplicate ability"),
        ]:
            path = b.watch("invalid", schema=2, extra=f"abilities = [{names}]")
            for command in ("check", "try"):
                done = subprocess.run(
                    [BINARY, command, path], capture_output=True, text=True, timeout=10
                )
                message = done.stdout + done.stderr
                assert done.returncode, message
                assert "invalid.site.abilities" in message and reason in message, message
        assert not (b.root / "state").exists()


def test_combined_abilities_keep_replies_while_picture_admission_is_pending():
    with bench() as b:
        path = b.watch("combined", source="web_news", schema=2, extra="""
abilities = ["comments", "pictures", "revisit"]
revisit_after_seconds = [3600]
[sites.media]
capture = true
kinds = ["image"]
[sites.extraction]
body = ["article"]
min_body_chars = 1
[sites.comments]
row = ".comment"
body = "p"
id_attribute = "data-id"
parent_attribute = "data-parent"
""")
        b.page(
            "https://one.test/a",
            '<h1>Update</h1><article>Open on Friday.<img src="/photo.jpg"></article>'
            '<div class="comment" data-id="first"><p>At nine?</p></div>'
            '<div class="comment" data-id="second" data-parent="first"><p>Yes.</p></div>',
        )
        receipt, = b.call("run", *b.options(), "--run-id", "trial", path)
        assert not receipt["refusals"]
        rows = {item["text"]: item for item in b.delivered()}
        assert len(rows) == 3
        article = rows["Open on Friday."]["item_id"]
        assert receipt["media_pending"][0]["item_id"] == article
        assert rows["At nine?"]["thread"]["root_id"] == article
        assert rows["Yes."]["thread"]["parent_id"] == rows["At nine?"]["item_id"]


def test_check_says_the_next_run_and_what_cannot_be_delivered():
    with bench() as b:
        known, other = b.watch("known"), b.watch("other", source="island_news")
        good, bad = b.call("check", known, other, code=1)
        assert good["ok"] and good["record_source"] == "outlet_fetch" and good["site_ids"] == ["known.site"]
        assert re.fullmatch(r"\d{4}-02-29T00:00:00Z", good["next_run"])
        assert not bad["ok"] and "island_news" in bad["error"] and "--any-source" in bad["error"]
        assert b.call("check", "--any-source", other)[0]["ok"]
        refused, = b.call("run", *b.options(), other)
        assert refused["what"] == "source_not_deliverable" and not b.delivered()
        run, = b.call("run", *b.options(), "--any-source", other)
        assert run["feed"]["written"] == 1 and b.delivered()[0]["record_source"] == "island_news"


def test_the_language_of_each_text_in_a_file_is_told():
    texts = ["この記事は日本語で書かれているので、すぐに分かります。", "short"]
    with tempfile.NamedTemporaryFile("w", suffix=".json") as file:
        json.dump(texts, file)
        file.flush()
        told = subprocess.run([BINARY, "probe", "languages", file.name], check=True, capture_output=True, text=True).stdout
    assert [json.loads(line)["language"] for line in told.splitlines()] == ["ja", "und"], told


def test_run_takes_several_files_at_once_under_one_run_id():
    with bench() as b:
        files = [b.watch("alpha"), b.watch("beta", host="two.test"), b.watch("gamma", path="/g", source="calendar")]
        plain = b.root / "plain"
        plain.mkdir()
        receipts = b.call("run", *b.options(), "--run-id", "night-1", "--watch-out", plain, *files)
        assert [r["watch_id"] for r in receipts] == ["alpha", "beta", "gamma"]
        for r in receipts:
            assert r["run_id"] == "night-1" and r["feed"]["written"] == 1, r  # each run is told of its own items
            line, = (plain / r["items_file"]).read_text().splitlines()
            item = json.loads(line)
            assert (item["schema"], item["watch_id"], item["change"]) == ("ghimera.watch-item/1", r["watch_id"], "new")
            assert item["body"] == f"Text of {r['watch_id']}" and item["robots"] == "allowed"
            beside = json.loads((plain / r["items_file"].replace(".items.jsonl", ".receipt.json")).read_text())
            assert beside["items_new"] == 1 and beside["items_file"] == r["items_file"]
            assert "feed" not in beside and "native" not in beside  # a ghimera.watch-run/1 reader is strict
        assert len(b.delivered()) == 3
        again, = b.call("run", *b.options(), "--run-id", "night-2", "--watch-out", plain, files[0])
        assert again["items_file"] == "" and len(list(plain.rglob("*.receipt.json"))) == 4
        assert "path segment" in b.call("run", *b.options(), "--run-id", "a/b", files[0], code=1)[0]["detail"]
        assert "real directory" in b.call("run", *b.options(), "--watch-out", b.root / "absent", files[0], code=1)[0]["detail"]


def test_a_recorded_run_can_be_checked_and_a_changed_log_is_found():
    with bench() as b:
        file, records = b.watch("alpha"), b.root / "records.toml"
        records.write_text(f'''schema = "ghimera.records/1"
[journal]
schema = "chimera.run-journal-config/1"
directory = "{b.root / "logs"}"
max_record_bytes = 1000000
max_journal_bytes = 10000000
max_summary_bytes = 1000000
max_records = 1000
[source_work]
schema = "ghimera.source-work/1"
max_operations = 20
max_page_bytes = 1000000
max_result_bytes = 1000000
max_operation_bytes = 4000000
max_store_bytes = 100000000
database_timeout_seconds = 5
''')

        def tell(command, run_id, code=0):
            done = subprocess.run([BINARY, command, "--records", records, "--run-id", run_id],
                                  capture_output=True, text=True, timeout=60)
            assert done.returncode == code, (done.returncode, done.stdout, done.stderr)
            return done.stdout + done.stderr

        runs = b.call("run", *b.options(), "--run-id", "night-1", "--records", records, file, b.watch("beta", host="two.test"))
        assert {run["run_log"]["run_id"] for run in runs} == {"night-1", "night-1.2"}, runs  # one log each
        for run in runs:
            assert run["feed"]["written"] == 1 and run["run_log"]["sealed"], run
            said = tell("run-log", run["run_log"]["run_id"])
            assert f"state=complete rows={run['run_log']['rows']} " in said, said
            assert "operations=1 writer_active=False unresolved=0" in tell("originals", run["run_log"]["run_id"])
        log = b.root / "logs/night-1/ledger.jsonl"
        log.write_bytes(log.read_bytes().replace(b"https://", b"https:/ ", 1))
        assert "run-log: " in tell("run-log", "night-1", 2)
        plain, = b.call("run", *b.options(), "--run-id", "night-2", file)
        assert "run_log" not in plain and not (b.root / "logs/night-2").exists()  # only where it is asked for


def ask(name, url, source="outlet_fetch", **more):
    return json.dumps({"schema": "ghimera.watch-request/1", "request_id": name, "record_source": source,
                       "requested_by": "analyst", "reason": "a gap", "urls": [url], **more})


def test_requests_are_answered_once_from_a_folder_or_the_command_line():
    with bench() as b:
        b.page("https://one.test/asked", "<article>Asked for</article>")
        folder = b.root / "requests"
        folder.mkdir()
        (folder / "good.json").write_text(ask("good", "https://one.test/asked"))
        (folder / "broken.json").write_text("{")
        (folder / "foreign.json").write_text(ask("foreign", "https://one.test/asked", "calendar"))
        (folder / "notes.txt").write_text("left alone")
        for path in folder.iterdir():
            os.utime(path, (time.time() - 5, time.time() - 5))
        lines = b.call("serve", *b.options(), "--specs", b.root / "specs", "--requests", folder,
                       "--watch-request-sources", "outlet_fetch", "--once")
        said = {line.get("request") or line.get("request_id"): line for line in lines}
        assert said["good"]["requested_by"] == "analyst" and said["good"]["watch_id"] == "req-good"
        assert said["good"]["feed"]["written"] == 1 and "failed" not in said["good"]
        assert "not one of [outlet_fetch]" in said["foreign.json"]["refused"] and said["broken.json"]["refused"]
        assert sorted(p.name for p in (folder / "done").iterdir()) == ["broken.json", "foreign.json", "good.json"]
        assert [p.name for p in folder.glob("*.*")] == ["notes.txt"]

        single = b.root / "single.json"
        single.write_text(ask("single", "https://one.test/asked"))
        answer, = b.call("request", *b.options(), "--allow-sources", "outlet_fetch", single)
        assert answer["request_id"] == "single" and answer["items_new"] == 1 and single.exists()
        refused, = b.call("request", *b.options(), single, code=1)  # no source allowed, as in Python
        assert refused["request"] == "single.json" and "not one of []" in refused["refused"]


def test_serve_fires_a_file_and_says_its_next_time():
    with bench() as b:
        b.watch("minute", schedule="* * * * *")
        b.watch("leap")
        proc = subprocess.Popen([BINARY, "serve", *map(str, b.options()), "--specs", str(b.root / "specs")],
                                stdout=subprocess.PIPE, text=True)
        try:
            lines = [json.loads(proc.stdout.readline()) for _ in range(3)]
        finally:
            proc.send_signal(signal.SIGTERM)
            proc.communicate(timeout=20)
        times, run = {line["watch_id"]: line for line in lines[:2]}, lines[2]
        assert set(times) == {"leap", "minute"} and all(len(line["spec_sha256"]) == 64 for line in times.values())
        assert run["watch_id"] == "minute" and run["items_new"] == 1
        assert run["run_id"] == re.sub(r"[-:]", "", times["minute"]["next_run"])  # named by the time it was due


def test_golive_reaches_a_running_serve_which_is_left_alone():
    with bench() as b:
        b.page("https://new.test/a", "<h1>New</h1><article>" + "Text of new. " * 20 + "</article>")
        file = b.watch("fresh", host="new.test", schedule="* * * * *").rename(b.root / "fresh.toml")
        kept = (b.root / "decisions.toml").read_text()
        (b.root / "leave.toml").write_text(DECISIONS.format(id="new", hosts='"new.test"'))
        place = ["--specs", b.root / "specs", "--decisions", b.root / "decisions.toml"]
        proc = subprocess.Popen([BINARY, "serve", *map(str, b.options()), "--reload-decisions", "--specs", str(b.root / "specs")],
                                stdout=subprocess.PIPE, text=True)

        def golive(*args):
            done = subprocess.run([BINARY, "golive", *map(str, [*args, *place])], capture_output=True, text=True, timeout=60)
            assert done.returncode == 0, (done.stdout, done.stderr)
            return done.stdout

        try:
            time.sleep(1)
            assert "Nothing was changed" in golive(file, "--decision", b.root / "leave.toml", "--replay", b.root)
            assert not list((b.root / "specs").glob("*.toml"))
            said = golive(file, "--decision", b.root / "leave.toml", "--replay", b.root, "--yes")
            assert "fresh.site: 1 item, 0 comments" in said and "Added decision new" in said, said
            time_set, run = (json.loads(proc.stdout.readline()) for _ in range(2))
            assert time_set["watch_id"] == run["watch_id"] == "fresh" and run["items_new"] == 1, run
            assert proc.poll() is None
            golive("--undo", "fresh", "--yes")
            assert (b.root / "decisions.toml").read_text() == kept and not list((b.root / "specs").glob("*.toml"))
        finally:
            proc.send_signal(signal.SIGTERM)
            proc.communicate(timeout=20)


def python_state():
    path = Path(__file__).parents[2] / "src/ghimera/watch_state.py"
    module = importlib.util.spec_from_file_location("ghimera_watch_state", path)
    loaded = importlib.util.module_from_spec(module)
    sys.modules[module.name] = loaded
    module.loader.exec_module(loaded)
    return loaded.WatchState


def leave_waiting(b, state_dir, out, hosts):
    """What the Python watch leaves when it stops between staging its items and writing them."""
    digest = b.call("check", b.watch("moved"))[0]["sha256"]
    state = python_state()(state_dir, create=True)
    receipt = {"schema": "ghimera.watch-run/1", "run_id": "old-run", "watch_id": "moved", "spec_sha256": digest,
               "record_source": "outlet_fetch", "egress": "node", "started_at": "2026-12-23T23:59:00Z",
               "finished_at": "2026-12-23T23:59:00Z", "list_pages": 0, "candidates": 0, "skipped_known": 0, "items_new": 0,
               "items_changed": 0, "items_unchanged": 0, "newest_published_at": "", "sites": {}, "hosts": [], "refusals": [],
               "items_file": ""}
    line = lambda value: json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"))  # noqa: E731
    state.start_archive_delivery("moved", "old-run", str(out.resolve()), line(receipt))
    payloads = []
    for host in hosts:
        item = {"schema": "ghimera.watch-item/1", "item_id": f"outlet_fetch.moved.{host}", "version": 2, "change": "changed",
                "watch_id": "moved", "spec_sha256": digest, "site_id": "moved.site", "record_source": "outlet_fetch",
                "item_kind": "article", "url": f"https://{host}/kept", "final_url": f"https://{host}/kept", "title": "島の話",
                "link_text": "", "published_at": "2026-12-23T08:00:00+09:00", "published_raw": "12/23 08:00",
                "published_precision": "minute", "author": "記者", "body": "本文", "language": "und",
                "language_source": "undetermined", "links": [], "content_type": "text/html", "content_sha256": "a" * 64,
                "body_sha256": "b" * 64, "extraction": "selectors", "fetched_at": "2026-12-24T00:00:01Z", "http_status": 200,
                "etag": '"e"', "last_modified": "", "egress": "node", "robots": "overridden",
                "robots_reason": "robots_override:old-decision:owner:read past", "content_signal": ""}
        payloads.append(line(item))
        with state.stage_archive_item("moved", "old-run", payloads[-1]):
            pass
    state.close()
    return payloads


def test_items_the_python_watch_left_waiting_are_delivered():
    for files in (False, True):
        with bench() as b:
            out = b.root / "plain"
            out.mkdir()
            payloads = leave_waiting(b, b.root / "state", out, ["one.test", "new.test"])
            extra = ["--watch-out", out] if files else []
            run, = b.call("run", *b.options(), *extra, b.root / "specs/moved.toml")
            assert run["taken_over"] == {"run_id": "old-run", "delivered": 1, "refused": {"terms_undecided": 1}}, run
            old, = [row for row in b.delivered() if row["watch"]["run_id"] == "old-run"]
            assert (old["item_id"], old["version"], old["text"]) == ("outlet_fetch.moved.one.test", 2, "本文")
            assert old["provenance"]["robots"] == "robots_override:recipe:owner" and old["language"] == ""
            if files:
                stem = out / "outlet_fetch/2026/12/23/moved.old-run"
                assert Path(f"{stem}.items.jsonl").read_text() == "".join(p + "\n" for p in payloads)
                receipt = json.loads(Path(f"{stem}.receipt.json").read_text())
                assert receipt["items_changed"] == 2 and receipt["finished_at"] == "2026-12-24T00:00:01Z"
                assert receipt["refusals"][0]["reason"] == "interrupted_archive_run"
                assert run["recovered"]["run_id"] == "old-run"
            else:  # what no decision covers is kept, and goes out once one does
                b.decide("fixture", "one.test", "new.test")
                assert b.call("run", *b.options(), b.root / "specs/moved.toml")[0]["taken_over"] == {"run_id": "old-run", "delivered": 1}
            assert "taken_over" not in b.call("run", *b.options(), *extra, b.root / "specs/moved.toml")[0]
            with contextlib.closing(sqlite3.connect(b.root / "state/watch-state.sqlite3")) as db:
                assert db.execute("SELECT count(*) FROM archive_delivery_runs").fetchone() == (0,)
            assert len([r for r in b.delivered() if r["watch"]["run_id"] == "old-run"]) == (1 if files else 2)


def standing(sock, recipe, **more):
    config = request(sock, "configurations", {"id": recipe, "mode": "standing", "recipe": recipe}, 201)
    held = request(sock, "collections", {"configuration_id": recipe, "revision": config["revision"],
                                         "idempotency_key": recipe, **more}, 202)
    return f"collections/{held['id']}", held


def settled(sock, path):
    return wait_until(lambda: request(sock, path), lambda run: "receipt" in run)["receipt"]


def test_new_hosts_reach_the_next_run_while_another_is_reading():
    """Runs with different decisions share one delivery queue: each item goes out under its own run's decisions."""
    with bench() as b:
        slow = b.watch("slow")
        slow.write_text(slow.read_text().replace('kind = "item" }]', 'kind = "item" }, { url = "https://one.test/held", kind = "item" }]'))
        b.page("https://one.test/held", "")
        held = b.root / "bodies" / b.pages["https://one.test/held"]["body"]
        held.unlink()
        os.mkfifo(held, 0o600)
        b.watch("fresh", host="new.test")
        sock = b.root / "api.sock"
        command = [BINARY, "api", "--socket", str(sock), "--specs", str(b.root / "specs"), *map(str, b.options()),
                   "--allow-sources", "outlet_fetch", "--parallel-standing-sources", "--standing-slots", "3", "--reload-decisions"]
        with service(command, sock):
            capabilities = request(sock, "capabilities")
            assert capabilities["standing_slots"] == 3 and capabilities["parallel_outlet_standing"]
            route, collection = standing(sock, "slow", run_now=True)
            slow_run = f"{route}/runs/{collection['active_run']}"

            def writer():
                try:
                    return os.fdopen(os.open(held, os.O_WRONLY | os.O_NONBLOCK), "wb")
                except OSError:
                    return None

            with wait_until(writer, bool) as page:
                b.decide("later", "new.test")  # the slow run's own host is gone from the file
                route, collection = standing(sock, "fresh", run_now=True)
                fresh = settled(sock, f"{route}/runs/{collection['active_run']}")
                assert fresh["feed"]["written"] == 1 and not fresh["feed"]["delivery_pending"], fresh
                assert request(sock, slow_run)["state"] == "running"
                (b.root / "decisions.toml").write_text('schema = "ghimera.decisions/1"\n[[decision]]\nid = ')
                again = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "again"}, 202)
                kept = settled(sock, f"{route}/runs/{again['id']}")
                assert "does not parse" in kept["decisions_kept"] and not kept["refusals"], kept
                page.write(b"<article>Held page</article>")
            finished = settled(sock, slow_run)
            assert finished["feed"]["written"] == 2 and not finished["refusals"] and "decisions_kept" not in finished, finished
            b.decide("last", "new.test")
            route = slow_run.split("/runs/")[0]
            after = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "after"}, 202)
            refused = settled(sock, f"{route}/runs/{after['id']}")
            assert {r["reason"] for r in refused["refusals"]} == {"terms_undecided"}, refused
        assert {row["provenance"]["terms_decision_id"] for row in b.delivered()} == {"fixture", "later"}


def test_a_scheduled_api_run_reads_only_the_sites_whose_time_came():
    with bench() as b:
        b.page("https://two.test/b", "<article>Often</article>")
        b.watch("mixed", schema=2, extra='''schedule = "0 0 29 2 *"
[[sites]]
site_id = "often"
schedule = "* * * * *"
hosts = ["two.test"]
seeds = [{ url = "https://two.test/b", kind = "item" }]
''')
        sock = b.root / "api.sock"
        command = [BINARY, "api", "--socket", str(sock), "--specs", str(b.root / "specs"), *map(str, b.options()),
                   "--allow-sources", "outlet_fetch"]
        with service(command, sock):
            route, collection = standing(sock, "mixed")
            assert collection["next_run_at"] - time.time() <= 60
        with contextlib.closing(sqlite3.connect(b.root / "state/watch-state.sqlite3")) as db, db:  # the time comes
            db.execute("UPDATE native_control SET value=json_set(value,'$.next_run_at',?) WHERE kind='collections'",
                       (time.time() // 60 * 60,))
        with service(command, sock):
            runs = wait_until(lambda: request(sock, route + "/runs"), lambda value: value["items"])
            due = settled(sock, f"{route}/runs/{runs['items'][0]['id']}")
            assert set(due["sites"]) == {"often"}, due
            asked = request(sock, route + "/actions", {"action": "run_now", "idempotency_key": "now"}, 202)
            assert set(settled(sock, f"{route}/runs/{asked['id']}")["sites"]) >= {"mixed.site"}


if __name__ == "__main__":
    BINARY = sys.argv[1]
    for name, test in list(globals().items()):
        if name.startswith("test_") and (len(sys.argv) < 3 or sys.argv[2] in name):
            test()
            print("ok  ", name, flush=True)
