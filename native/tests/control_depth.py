"""Read back delivered versions and proofs after a deep walk and a collector restart."""

import gzip
import hashlib
import json
import sys
import tempfile
from pathlib import Path

from control_fixtures import request, service, wait_until


def digest(value):
    return hashlib.sha256(value.encode()).hexdigest()


def prepare(root):
    manifest = json.loads((Path(__file__).parent / "fixtures/depth.json").read_text())
    origin = manifest["origin"]
    bodies = root / "bodies"
    bodies.mkdir()
    replay = []
    seeds = []

    def provide(path, text, mime="text/html", *, reader=None, **headers):
        name = str(len(replay))
        (bodies / name).write_text(text)
        url = origin + path
        if reader:
            seeds.append(f'{{kind="{reader}", url="{url}"}}')
        replay.append(
            {"url": url, "body": name, "status": 200, "headers": {"content-type": mime, **headers}}
        )

    provide("robots.txt", "User-agent: *\nAllow: /\n", "text/plain")
    provide(
        "start",
        """<link rel="alternate" hreflang="ko" href="/story/ko">
        <a href="/story/head">Head</a><a href="/story/edition">Edition</a>
        <a href="/section">Archive</a>""",
        reader="list",
        link="</story/header>; rel=item",
    )
    provide("section", '<a href="/story/section">Section</a><a href="/archive/2020">Year</a>')
    provide("archive/2020", '<a href="/story/old">Old</a><a href="/archive?page=2">Next</a>')
    provide(
        "archive?page=2",
        '<a href="/story/number">Page</a><a rel="next" href="/archive?cursor=b3BhY2U">Next</a>',
    )
    provide("archive?cursor=b3BhY2U", '<a href="/story/cursor">End</a>')
    for i in range(1, 10):
        path = "feed" if i == 9 else "head"
        provide(
            f"f{i}.xml",
            f"<rss><channel><item><link>{origin}story/{path}</link></item></channel></rss>",
            "application/rss+xml",
            reader="feed",
        )

    def sitemap(path, target, *, index=False):
        outer, inner = ("sitemapindex", "sitemap") if index else ("urlset", "url")
        provide(
            path,
            f'<{outer} xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><{inner}><loc>'
            f"{origin}{target}</loc></{inner}></{outer}>",
            "application/xml",
            reader=None if path == "leaf.xml" else "sitemap",
        )

    for i in range(1, 10):
        sitemap(
            f"s{i}.xml",
            "leaf.xml" if i == 2 else "story/map" if i == 9 else "story/head",
            index=i == 2,
        )
    sitemap("leaf.xml", "story/nested")
    expected = {}
    for path in manifest["originals"]:
        link = '<link rel="canonical" href="/story/head">' if path == "story/edition" else ""
        body = (
            f"<html><head>{link}</head><body><article><h1>Announcement {path}</h1>"
            f"<p>The port published the {path} bulletin this morning.</p></article></body></html>"
        )
        provide(path, body)
        expected[origin + path] = digest(body)

    (root / "index.jsonl").write_text("\n".join(map(json.dumps, replay)))
    (root / "port.toml").write_text(f"""schema = "ghimera.watch/2"
watch_id = "port"
title = "Synthetic port"
record_source = "web_news"
schedule = "0 0 29 2 *"
[[sites]]
site_id = "port"
hosts = ["example.org"]
follow = ["/story/"]
discovery_depth = 6
max_pages_per_run = 64
max_items_per_run = 32
seeds = [{", ".join(seeds)}]
""")
    (root / "decisions.toml").write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "port"
sources = ["web_news"]
hosts = ["example.org"]
decision = "collect"
robots = "obey"
""")
    return expected


def exercise(binary, root, fixture=prepare, extra=()):
    expected = fixture(root)
    sock, state, out = root / "service.sock", root / "state", root / "out"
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
        *extra,
    ]

    def coverage(collection, run):
        route = f"collections/{collection}/runs/{run}"
        result = wait_until(
            lambda: request(sock, route), lambda row: "receipt" in row, timeout=40 if extra else 10
        )
        assert result["state"] == "completed", result["state"]
        return request(sock, route + "/coverage")

    with service(command, sock):
        for mode in ("standing", "mission"):
            budget = {"max_requests": 96, "max_seconds": 120} if mode == "mission" else {}
            config = request(
                sock, "configurations", {"id": mode, "mode": mode, "recipe": "port", **budget}, 201
            )
            start = request(
                sock,
                "collections",
                {
                    "configuration_id": mode,
                    "revision": config["revision"],
                    "idempotency_key": mode,
                    **({"run_now": True} if mode == "standing" else {}),
                },
                202,
            )
            report = coverage(start["id"], start["active_run"])
            if extra:
                counts = report["acquisition"]["port"]
                assert counts["dynamic_actions"] == 6 and counts["dynamic_versions"] == 15
                assert counts["browser_rendered"] == 1
                assert report["stages"]["dynamic_exhausted"] == 1
                assert report["stages"]["multiple_origins"] == 1
            delivery = report["delivery"]
            assert delivery["written"] == len(expected) and not delivery["pending"], delivery
            proofs = [record for row in report["candidates"] for record in row.get("records", [])]
            assert len(proofs) == len(expected)
            assert all(
                record["verified"] and record["batch_sha256"] in delivery["verified_batches"]
                for record in proofs
            )
            assert {record["source_sha256"] for record in proofs} == set(expected.values())
            if mode == "standing":
                standing = start["id"]
            else:
                private = state / "missions" / start["id"]

    with service(command, sock):
        again = request(
            sock,
            f"collections/{standing}/actions",
            {"action": "run_now", "idempotency_key": "again"},
            202,
        )
        assert coverage(standing, again["id"])["delivery"]["written"] == 0
        assert request(sock, "metrics")["outbox"]["entries"] == 0

    for destination in (out, private):
        rows = [
            json.loads(line)
            for path in destination.rglob("*.items.jsonl.gz")
            for line in gzip.decompress(path.read_bytes()).splitlines()
        ]
        assert len(rows) == len(expected)
        assert all(row["version"] == 1 and row["title"] and row["text"] for row in rows)
        assert {row["url"]: row["watch"]["body_sha256"] for row in rows} == expected


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ghn-depth-") as temporary:
        exercise(sys.argv[1], Path(temporary))
