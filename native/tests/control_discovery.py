"""Publisher and feed discovery, overlapping leads, changes and recovery."""

import contextlib
import gzip
import hashlib
import json
import sqlite3
import tempfile
import time
from pathlib import Path

from control_fixtures import request, service, wait_until


def test_overlapping_publisher_routes_settle_one_article_version(binary):
    with tempfile.TemporaryDirectory(prefix="ghn-") as temporary:
        root = Path(temporary)
        recipes, state, output, replay = (
            root / name for name in ("specs", "state", "out", "replay")
        )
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
            context = (
                "This synthetic report preserves source information across delivery boundaries. "
                * 4
            )
            (bodies / "shared").write_text(
                f"<article><h1>Shared report</h1><p>{context}"
                f'<a href="{citation}">reference</a>.</p></article>'
            )
            (bodies / "neighbor").write_text(
                f"<article><h1>Neighboring report</h1><p>{context}</p></article>"
            )
            (replay / "index.jsonl").write_text(
                "".join(
                    json.dumps(
                        {"url": url, "status": 200, "body": body, "headers": {"content-type": mime}}
                    )
                    + "\n"
                    for url, body, mime in (
                        ("https://paper.example.test/robots.txt", "robots", "text/plain"),
                        (shared, "shared", "text/html"),
                        (neighbor, "neighbor", "text/html"),
                    )
                )
            )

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
            binary,
            "api",
            "--socket",
            str(sock),
            "--specs",
            str(recipes),
            "--state",
            str(state),
            "--out",
            str(output),
            "--allow-sources",
            "official_media",
            "--decisions",
            str(decisions),
            "--replay",
            str(replay),
        ]

        def wait_run(collection, run):
            route = f"collections/{collection}/runs/{run}"
            receipt = wait_until(lambda: request(sock, route), lambda row: "receipt" in row)[
                "receipt"
            ]
            report = request(sock, route + "/coverage")
            assert report["schema"] == "ghimera.coverage/1"
            assert report["eligible_total"] is None and report["observed"]
            assert "example.test" not in json.dumps(report)
            delivery = report["delivery"]
            assert delivery["written"] == receipt["feed"]["written"]
            verified = {
                record["identity_sha256"]
                for candidate in report["candidates"]
                for record in candidate.get("records", [])
                if record["verified"] and record["batch_sha256"] in delivery["verified_batches"]
            }
            assert len(verified) == delivery["written"], report
            return receipt

        citation = "https://evidence.example.test/reference#first"
        write_fixtures(citation)
        with service(command, sock):
            for mode in ("standing", "mission"):
                budget = {"max_requests": 100, "max_seconds": 45} if mode == "mission" else {}
                configuration = request(
                    sock,
                    "configurations",
                    {
                        "id": mode,
                        "mode": mode,
                        "recipe": "paper",
                        **budget,
                    },
                    201,
                )
                started = request(
                    sock,
                    "collections",
                    {
                        "configuration_id": mode,
                        "revision": configuration["revision"],
                        "idempotency_key": mode,
                        **({"run_now": True} if mode == "standing" else {}),
                    },
                    202,
                )
                ident = started["id"]
                destination = output if mode == "standing" else state / "missions" / ident
                rows = delivered(wait_run(ident, started["active_run"]), destination, 2, 1)
                assert rows.keys() == {shared, neighbor}
                assert rows[shared]["version"] == 1 and rows[shared]["watch"]["links"] == [citation]
                if mode == "standing":
                    standing = ident
            assert request(sock, "metrics")["outbox"] == {
                "entries": 0,
                "items": 0,
                "reservations": 0,
            }

        corrected = "https://evidence.example.test/reference#correction"
        write_fixtures(corrected)
        with service(command, sock):
            route = f"collections/{standing}/actions"
            changed = request(sock, route, {"action": "run_now", "idempotency_key": "changed"}, 202)
            rows = delivered(wait_run(standing, changed["id"]), output, 1, 1)
            assert rows.keys() == {shared}
            assert rows[shared]["version"] == 2 and rows[shared]["watch"]["links"] == [corrected]
            repeat = request(
                sock, route, {"action": "run_now", "idempotency_key": "unchanged"}, 202
            )
            assert delivered(wait_run(standing, repeat["id"]), output, 0, 0) == {}
            assert request(sock, "metrics")["outbox"] == {
                "entries": 0,
                "items": 0,
                "reservations": 0,
            }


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
        (root / "decisions.toml").write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "publisher-replay"
sources = ["web_news"]
hosts = ["publisher.test"]
decision = "collect"
robots = "obey"
""")
        bodies = root / "bodies"
        bodies.mkdir()
        feed = (
            "<rss><channel><item><link>story</link>"
            "<pubDate>2026-12-03</pubDate></item></channel></rss>"
        )
        (bodies / "feed").write_text(feed)
        (bodies / "robots").write_text("User-agent: *\nAllow: /\n")
        (bodies / "story").write_text(
            '<h1>Edition</h1><article>See <a href="#note">the note</a>.</article>'
        )
        state = root / "state"
        state.mkdir(mode=0o700)
        db_path = state / "watch-state.sqlite3"
        page_prefix = "publisher:publisher-moved-feed:publisher "
        with contextlib.closing(sqlite3.connect(db_path)) as db, db:
            db.execute(
                "CREATE TABLE pages (url TEXT PRIMARY KEY, etag TEXT NOT NULL DEFAULT '',"
                " last_modified TEXT NOT NULL DEFAULT '', body_sha256 TEXT NOT NULL DEFAULT '',"
                " checked_at REAL NOT NULL)"
            )
            db.execute(
                "INSERT INTO pages VALUES (?,?,?,?,?)",
                (
                    page_prefix + seed,
                    '"legacy"',
                    "",
                    hashlib.sha256(feed.encode()).hexdigest(),
                    0.0,
                ),
            )

        def replay(path, etag, status=200):
            entries = [
                dict(url=origin + "/robots.txt", status=200, body="robots"),
                dict(
                    url=origin + path,
                    status=status,
                    body="feed",
                    headers={
                        "content-type": "application/rss+xml",
                        "etag": etag,
                    },
                ),
            ]
            if path != "/feed":
                entries.append(dict(url=seed, status=302, body="feed", headers={"location": path}))
            if status == 200:
                entries.append(
                    dict(
                        url=origin + path.rsplit("/", 1)[0] + "/story",
                        status=200,
                        body="story",
                        headers={"content-type": "text/html"},
                    )
                )
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, entries)))

        def receipt(route, run_id):
            return wait_until(
                lambda: request(sock, f"{route}/runs/{run_id}"), lambda row: "receipt" in row
            )["receipt"]

        def follow_run(route, key):
            result = request(
                sock, route + "/actions", {"action": "run_now", "idempotency_key": key}, 202
            )
            return receipt(route, result["id"])

        def article_ids(destination):
            return {
                json.loads(gzip.decompress(path.read_bytes()))["item_id"]
                for path in destination.rglob("*.items.jsonl.gz")
            }

        def checkpoint():
            with contextlib.closing(sqlite3.connect(db_path)) as db:
                return db.execute(
                    "SELECT response_url,etag,body_sha256 FROM pages WHERE url=?",
                    (page_prefix + "discovery " + seed,),
                ).fetchone()

        command = [
            binary,
            "api",
            "--socket",
            str(sock),
            "--specs",
            str(root),
            "--state",
            str(root / "state"),
            "--out",
            str(root / "out"),
            "--replay",
            str(root),
            "--decisions",
            str(root / "decisions.toml"),
            "--allow-sources",
            "web_news",
        ]
        replay("/edition-a/feed", '"shared"')
        with service(command, sock):
            config = request(
                sock,
                "configurations",
                {"id": "standing", "mode": "standing", "recipe": "publisher"},
                201,
            )
            standing = request(
                sock,
                "collections",
                {
                    "configuration_id": "standing",
                    "revision": config["revision"],
                    "idempotency_key": "start",
                    "run_now": True,
                },
                202,
            )
            route = f"collections/{standing['id']}"
            assert receipt(route, standing["active_run"])["feed"]["written"] == 1
            repeated = follow_run(route, "repeat-first-location")
            assert (
                repeated["feed"]["written"] == 0
                and repeated["sites"]["publisher"]["list_unchanged"] == 1
            )
        raw_digest = hashlib.sha256(feed.encode()).hexdigest()
        assert checkpoint() == (origin + "/edition-a/feed", "", raw_digest)

        replay("/edition-b/feed", '"shared"')
        with service(command, sock):
            moved = follow_run(route, "second-location")
            assert moved["feed"]["written"] == 1, moved
            config = request(
                sock,
                "configurations",
                {
                    "id": "mission",
                    "mode": "mission",
                    "recipe": "publisher",
                    "max_requests": 5,
                    "max_seconds": 30,
                },
                201,
            )
            mission = request(
                sock,
                "collections",
                {
                    "configuration_id": "mission",
                    "revision": config["revision"],
                    "idempotency_key": "mission",
                },
                202,
            )
            assert (
                receipt(f"collections/{mission['id']}", mission["active_run"])["feed"]["written"]
                == 1
            )
            assert article_ids(root / "state" / "missions" / mission["id"]) == {
                origin + "/edition-b/story"
            }
        assert checkpoint() == (origin + "/edition-b/feed", "", raw_digest)

        replay("/edition-b/feed", '"shared"', status=304)
        with service(command, sock):
            refused = follow_run(route, "unsolicited-304")
            assert refused["feed"]["written"] == 0
            assert any(entry["reason"] == "list_unavailable" for entry in refused["refusals"]), (
                refused
            )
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
        assert article_ids(root / "out") == {
            origin + path for path in ("/edition-a/story", "/edition-b/story", "/story")
        }
        with contextlib.closing(sqlite3.connect(db_path)) as db:
            assert db.execute(
                "SELECT etag,body_sha256 FROM pages WHERE url=?", (page_prefix + seed,)
            ).fetchone() == ('"legacy"', raw_digest)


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
        (root / "decisions.toml").write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "fixture-headline"
sources = ["web_news"]
hosts = ["headline.test"]
decision = "collect"
robots = "obey"
""")

        def replay(headline, *, feed_status=200, rss_article_status=200):
            rss = (
                "<rss><channel>"
                + "".join(
                    f"<item><title>{headline} {name}</title><link>{host}/{name}</link>"
                    "<pubDate>Tue, 08 Dec 2026 12:34:56 GMT</pubDate></item>"
                    for name in ("rss-story", "page-story")
                )
                + "</channel></rss>"
            )
            atom = (
                f'<feed xmlns="http://www.w3.org/2005/Atom"><entry>'
                f"<title>{headline} atom-story</title>"
                f'<link href="{host}/atom-story"/>'
                "<published>2026-12-08T05:30:00+09:00</published></entry></feed>"
            )
            rows = []
            for path, status, media, body, etag in (
                ("robots.txt", 200, "text/plain", "User-agent: *\nAllow: /\n", ""),
                ("rss", feed_status, "application/rss+xml", rss, f'"{headline}"'),
                ("atom", feed_status, "application/atom+xml", atom, f'"{headline}"'),
                (
                    "rss-story",
                    rss_article_status,
                    "text/html",
                    '<article><p>Publication <a href="/evidence#section">'
                    "cites one source.</a></p></article>",
                    '"stable"',
                ),
                (
                    "atom-story",
                    200,
                    "text/html",
                    "<article><p>Atom coverage.</p></article>",
                    '"stable"',
                ),
                (
                    "page-story",
                    200,
                    "text/html",
                    "<article><h1>Authoritative title</h1><p>Coverage.</p></article>",
                    '"stable"',
                ),
            ):
                (bodies / path).write_text(body)
                rows.append(
                    {
                        "url": f"{host}/{path}",
                        "body": path,
                        "status": status,
                        "headers": {"content-type": media, "etag": etag},
                    }
                )
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, rows)))

        def start(mode):
            options = {"run_now": True} if mode == "standing" else {}
            limits = {"max_requests": 12, "max_seconds": 30} if mode == "mission" else {}
            config = request(
                sock, "configurations", {"id": mode, "mode": mode, "recipe": "news", **limits}, 201
            )
            return request(
                sock,
                "collections",
                {
                    "configuration_id": mode,
                    "revision": config["revision"],
                    "idempotency_key": mode,
                    **options,
                },
                202,
            )

        def finished(collection, run, count):
            result = wait_until(
                lambda: request(sock, f"collections/{collection}/runs/{run}"),
                lambda value: "receipt" in value,
            )
            receipt = result["receipt"]
            assert result["state"] == "completed" and receipt["feed"]["written"] == count, receipt
            return receipt

        def run_now(collection, token):
            return request(
                sock,
                f"collections/{collection}/actions",
                {"action": "run_now", "idempotency_key": token},
                202,
            )["id"]

        def items(directory):
            return [
                json.loads(line)
                for path in directory.rglob("*.items.jsonl.gz")
                for line in gzip.decompress(path.read_bytes()).splitlines()
            ]

        command = [
            binary,
            "api",
            "--socket",
            str(sock),
            "--state",
            str(state),
            "--out",
            str(out),
            "--specs",
            str(root),
            "--decisions",
            str(root / "decisions.toml"),
            "--replay",
            str(root),
            "--allow-sources",
            "web_news",
        ]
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
            assert any(
                row["url"] == host + "/rss-story" and row["reason"] == "item_unavailable"
                for row in receipt["refusals"]
            ), receipt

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
        assert {
            row["item_id"]: (row["title"], row["version"])
            for row in items(state / "missions" / mission["id"])
        } == {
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
        (root / "decisions.toml").write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "fixture-feed-dates"
sources = ["outlet_fetch"]
hosts = ["press.example.test"]
decision = "collect"
robots = "obey"
""")
        rss = "<rss><channel><item><title>RSS story</title><link>" + host + "/story/rss</link>"
        rss += "<pubDate>Tue, 08 Dec 2026 12:34:56 GMT</pubDate></item></channel></rss>"
        atom = (
            '<feed xmlns="http://www.w3.org/2005/Atom">'
            + "".join(
                f'<entry><title>Atom story</title><link href="{host}/story/{name}"/>'
                "<published>2026-12-08T05:30:00+09:00</published></entry>"
                for name in ("atom", "dated")
            )
            + "</feed>"
        )

        def replay(feed_status, reference):
            pages = (
                ("/robots.txt", "robots", "text/plain", "User-agent: *\nAllow: /\n"),
                ("/rss", "rss", "application/rss+xml", rss),
                ("/atom", "atom", "application/atom+xml", atom),
                (
                    "/story/rss",
                    "story-rss",
                    "text/html",
                    f'<article><h1>RSS story</h1><a href="/evidence#{reference}">'
                    "Reference</a></article>",
                ),
                (
                    "/story/atom",
                    "story-atom",
                    "text/html",
                    "<article><h1>Atom story</h1><p>Evidence</p></article>",
                ),
                (
                    "/story/dated",
                    "story-dated",
                    "text/html",
                    '<meta property="article:published_time" content="2026-12-07T12:00:00Z">'
                    "<article><h1>Dated story</h1><p>Evidence</p></article>",
                ),
            )
            entries = []
            for path, name, media, body in pages:
                (bodies / name).write_text(body)
                entries.append(
                    {
                        "url": host + path,
                        "body": name,
                        "status": feed_status if path in {"/rss", "/atom"} else 200,
                        "headers": {"content-type": media, "etag": '"fixture"'},
                    }
                )
            (root / "index.jsonl").write_text("\n".join(map(json.dumps, entries)))

        def finished(collection, run, count):
            result = wait_until(
                lambda: request(sock, f"collections/{collection}/runs/{run}"),
                lambda value: "receipt" in value,
            )
            assert (
                result["state"] == "completed" and result["receipt"]["feed"]["written"] == count
            ), result

        def emitted(directory):
            return [
                json.loads(line)
                for path in directory.rglob("*.items.jsonl.gz")
                for line in gzip.decompress(path.read_bytes()).splitlines()
            ]

        def start(mode):
            options = {"run_now": True} if mode == "standing" else {}
            limits = {"max_requests": 20, "max_seconds": 30} if mode == "mission" else {}
            config = request(
                sock, "configurations", {"id": mode, "mode": mode, "recipe": "feed", **limits}, 201
            )
            return request(
                sock,
                "collections",
                {
                    "configuration_id": mode,
                    "revision": config["revision"],
                    "idempotency_key": mode,
                    **options,
                },
                202,
            )

        command = [
            binary,
            "api",
            "--socket",
            str(sock),
            "--state",
            str(state),
            "--out",
            str(out),
            "--specs",
            str(root),
            "--decisions",
            str(root / "decisions.toml"),
            "--replay",
            str(root),
            "--allow-sources",
            "outlet_fetch",
        ]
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
        assert (
            entries[host + "/story/rss"]["watch"]["published_raw"]
            == "Tue, 08 Dec 2026 12:34:56 GMT"
        )
        # Replay pacing advances an in-memory clock that resets when the daemon restarts.
        with contextlib.closing(sqlite3.connect(state / "watch-state.sqlite3")) as db, db:
            revisitable = db.execute(
                "UPDATE items SET first_seen = ? WHERE watch_id = 'plain_feed'", (time.time() - 60,)
            ).rowcount
            assert revisitable == 3
        replay(304, "updated")
        with service(command, sock):
            run = request(
                sock,
                f"collections/{standing['id']}/actions",
                {"action": "run_now", "idempotency_key": "revisit"},
                202,
            )
            finished(standing["id"], run["id"], 1)
        (changed,) = (item for item in emitted(out) if item["version"] > 1)
        assert changed["item_id"] == entries[host + "/story/rss"]["item_id"]
        assert changed["version"] == 2 and changed["published_at"] == expected[changed["url"]]
        assert changed["watch"]["links"] == [host + "/evidence#updated"]

        replay(200, "updated")
        with service(command, sock):
            mission = start("mission")
            finished(mission["id"], mission["active_run"], 3)
        assert {
            item["url"]: item["published_at"]
            for item in emitted(state / "missions" / mission["id"])
        } == expected
        assert len(emitted(out)) == 4


def test_plain_feed_frontier_survives_a_rolling_feed(binary):
    for mode in ("standing", "mission"):
        _rolling_feed(binary, mode)


def _rolling_feed(binary, mode):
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
        decisions.write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "rolling-feed-fixture"
sources = ["outlet_fetch"]
hosts = ["press.example.test"]
decision = "collect"
robots = "obey"
""")

        def publish(entries, *, first_status=200, feed_status=200):
            document = (
                "<feed>"
                + "".join(
                    f'<entry><title>{name}</title><link href="{host}/story/{name}"/>'
                    f"<published>{date}</published></entry>"
                    for name, date in entries
                )
                + "</feed>"
            )
            pages = [
                ("/robots.txt", "robots", "text/plain", "User-agent: *\nAllow: /\n", 200),
                ("/feed", "feed", "application/atom+xml", document, feed_status),
            ]
            for name in dates:
                pages.append(
                    (
                        f"/story/{name}",
                        name,
                        "text/html",
                        f'<article><h1>{name}</h1><a href="/source#{name}">Citation</a></article>',
                        first_status if name == "first" else 200,
                    )
                )
            routes = []
            for path, name, mime, document, status in pages:
                (bodies / name).write_text(document)
                routes.append(
                    {
                        "url": host + path,
                        "body": name,
                        "status": status,
                        "headers": {
                            "content-type": mime,
                            "etag": '"' + hashlib.sha256(document.encode()).hexdigest() + '"',
                        },
                    }
                )
            (replay / "index.jsonl").write_text("\n".join(map(json.dumps, routes)))

        def finished(run):
            return wait_until(
                lambda: request(sock, f"{route}/runs/{run}"),
                lambda value: "receipt" in value,
                timeout=20,
            )["receipt"]

        def trigger(name):
            if mode == "mission":
                run = request(
                    sock, route + "/rounds", {"round_id": name, "resume_recipe": True}, 202
                )
            else:
                run = request(
                    sock,
                    route + "/actions",
                    {"action": "run_now", "idempotency_key": name},
                    202,
                )
            return finished(run["id"])

        def observed():
            folder = out if mode == "standing" else state / "missions" / collection["id"]
            rows = [
                json.loads(line)
                for path in folder.rglob("*.items.jsonl.gz")
                for line in gzip.decompress(path.read_bytes()).splitlines()
            ]
            return {
                row["url"].rsplit("/", 1)[1]: row
                for row in sorted(rows, key=lambda item: item["version"])
            }

        command = [
            binary,
            "api",
            "--socket",
            str(sock),
            "--state",
            str(state),
            "--out",
            str(out),
            "--specs",
            str(root),
            "--decisions",
            str(decisions),
            "--replay",
            str(replay),
            "--allow-sources",
            "outlet_fetch",
        ]
        publish([(name, dates[name]) for name in ("first", "brief")])
        with service(command, sock):
            budget = {"max_requests": 40, "max_seconds": 90} if mode == "mission" else {}
            config = request(
                sock,
                "configurations",
                {"id": mode, "mode": mode, "recipe": "watch", **budget},
                201,
            )
            options = (
                {"await_rounds": True, "defer_initial_run": True}
                if mode == "mission"
                else {"run_now": True}
            )
            collection = request(
                sock,
                "collections",
                {
                    "configuration_id": mode,
                    "revision": config["revision"],
                    "idempotency_key": mode,
                    **options,
                },
                202,
            )
            route = f"collections/{collection['id']}"
            initial = (
                trigger("initial") if mode == "mission" else finished(collection["active_run"])
            )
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
