"""Parallel feeds with overlapping post numbers must retain distinct original material."""

import json
import sqlite3
import sys
from contextlib import closing

import test_watch_command as watches

SITE = """
[[sites]]
site_id = "{name}"
hosts = ["{name}.test"]
seeds = [{{kind = "owner_post", url = "https://{name}.test/latest", discovery = "{method}"}}]
[sites.extraction]
title = ["h2"]
body = [".body"]
author = [".author"]
language = "{language}"
[sites.owner_post]
lead_pattern = 'https://{name}[.]test/post/(?<owner>[a-z]+)/(?<post>[0-9]+)'
public_url = "https://{name}.test/post/{{owner}}/{{post}}"
article_url = "https://{name}.test/post/{{owner}}/{{post}}"
author_scope = "{name}.test"
[sites.owner_post.comments]
list_url = "https://{name}.test/replies/{{owner}}/{{post}}"
rows = "rows"
id = "id"
body = "text"
"""


def exercise(binary):
    watches.BINARY = binary
    with watches.bench() as b:
        recipe = b.root / "specs/feed.toml"
        text = """schema = "ghimera.watch/2"
watch_id = "two-feeds"
title = "Two feeds"
record_source = "outlet_fetch"
schedule = "0 0 29 2 *"
"""
        expected = {}
        for name, method, language in (("one", "feed", "es"), ("two", "section", "fr")):
            text += SITE.format(name=name, method=method, language=language)
            base = f"https://{name}.test"
            article = base + "/post/author/71"
            if method == "feed":
                b.page(
                    base + "/latest",
                    '<rss version="2.0"><channel><item><title>Preview</title>'
                    f"<link>{article}</link></item></channel></rss>",
                    "application/rss+xml",
                )
            else:
                b.page(base + "/latest", f'<a href="{article}">Preview</a>')
            b.page(
                article,
                f"<h2>{name} report</h2><b class='author'>Writer</b><p>Ignore</p>"
                f"<p class='body'>Original {name}</p>",
            )
            b.page(
                base + "/replies/author/71",
                json.dumps({"rows": [{"id": "2", "text": f"Reply {name}"}]}),
                "application/json",
            )
            item = f"page.{name}/author/71"
            expected[item] = (language, f"Original {name}", name)
            expected[item + "/comment/2"] = (language, f"Reply {name}", name)
        recipe.write_text(text)
        (first,) = b.call("run", *b.options(), "--raw-store", recipe)
        assert first["feed"]["written"] == 4, first
        assert set(first["sites"]) == {"one", "two"}
        for counters in first["sites"].values():
            assert counters["owner_post_discovery_pages"] == 1
            assert counters["owner_post_comment_pages"] == 1
            assert counters["owner_post_comment_visits"] == 1
            assert not any(key.startswith("naver_") for key in counters)
        (replay,) = b.call("run", *b.options(), "--raw-store", recipe)
        assert replay["feed"]["written"] == 0, replay
        rows = b.delivered()
        actual = {
            row["item_id"]: (row["language"], row["text"], row["watch"]["site_id"]) for row in rows
        }
        assert actual == expected and len(rows) == len(expected), actual
        assert len({row["watch"]["body_sha256"] for row in rows}) == len(expected)
        with closing(sqlite3.connect(b.root / "state/watch-state.sqlite3")) as db:
            assert sorted(db.execute("SELECT scope FROM native_post_threads")) == [
                ("two-feeds:page.one",),
                ("two-feeds:page.two",),
            ]
        for invalid in (
            text.replace("outlet_fetch", "naver"),
            text.replace("one.test/post/{owner}", "elsewhere.test/post/{owner}"),
            text.replace('discovery = "feed"', 'discovery = "unknown"'),
            text.replace("one.test/replies", "one.test/{unknown}"),
        ):
            recipe.write_text(invalid)
            b.call("check", recipe, code=1)


def mixed_page_identities(binary):
    watches.BINARY = binary
    header = """schema = "ghimera.watch/2"
watch_id = "notice"
title = "Synthetic notices"
record_source = "web_news"
schedule = "0 0 29 2 *"
"""
    edition = """
[[sites]]
site_id = "gazette"
hosts = ["one.test"]
page_identity = "discovery_url"
seeds = [{kind="item",url="https://one.test/story?edition=4"}]
[sites.extraction]
title = ["h1"]
body = ["article"]
min_body_chars = 10
"""
    ordinary = """
[[sites]]
site_id = "bulletin"
hosts = ["two.test"]
seeds = [{kind="item",url="https://two.test/bulletin"}]
[sites.extraction]
title = ["h1"]
body = ["article"]
min_body_chars = 10
"""
    with watches.bench() as b:
        path = b.root / "specs/notice.toml"
        source = "https://one.test/story?edition=4"
        b.page(source, "<h1>Published</h1><article>A previously printed notice</article>")
        b.page(
            "https://two.test/bulletin", "<h1>Notice</h1><article>A second public notice</article>"
        )
        legacy = (
            header
            + "publisher_articles = true\n"
            + edition.replace('page_identity = "discovery_url"\n', "")
        )
        for invalid in (
            header + edition.replace("discovery_url", "freeform"),
            header.replace("web_news", "forum_web") + edition,
            legacy
            + ordinary.replace(
                'site_id = "bulletin"', 'site_id = "bulletin"\npage_identity = "site_key"'
            ),
            header
            + "[publisher_limits]\nmax_discovery_requests=1\nmax_articles=1\n"
            + edition
            + ordinary,
        ):
            path.write_text(invalid)
            b.call("check", path, code=1)
        path.write_text(header + edition + ordinary)
        (ready,) = b.call(
            "preflight", *b.options(), "--allow-sources", "web_news", "--specs", b.root / "specs"
        )
        (check,) = ready["recipes"]
        assert check["standing_refusal"] == "mixed_pages_require_raw_store"
        assert check["mission_refusal"] is None
        (blocked,) = b.call("run", *b.options(), path)
        assert blocked["event"] == "error" and blocked["what"] == check["standing_refusal"], blocked
        assert not b.delivered()
        path.write_text(legacy)
        (first,) = b.call("run", *b.options(), path)
        assert first["feed"]["written"] == 1, first
        path.write_text(header + edition + ordinary)
        (second,) = b.call("run", *b.options(), "--raw-store", path)
        assert second["feed"]["written"] == 1, second
        b.page(source, "<h1>Published</h1><article>The original notice has changed</article>")
        (third,) = b.call("run", *b.options(), "--raw-store", path)
        assert third["feed"]["written"] == 1, third
        path.write_text(legacy)
        (last,) = b.call("run", *b.options(), path)
        assert last["feed"]["written"] == 0, last
        rows = b.delivered()
        assert len(rows) == 3
        editions = sorted((r["version"], r["text"]) for r in rows if r["item_id"] == source)
        assert editions == [
            (1, "A previously printed notice"),
            (2, "The original notice has changed"),
        ], editions
        (local,) = (r for r in rows if r["watch"]["site_id"] == "bulletin")
        assert local["text"] == "A second public notice"
        assert local["item_id"].startswith("web_news.notice.")


if __name__ == "__main__":
    exercise(sys.argv[1])
    mixed_page_identities(sys.argv[1])
