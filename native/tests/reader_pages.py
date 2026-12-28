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


if __name__ == "__main__":
    exercise(sys.argv[1])
