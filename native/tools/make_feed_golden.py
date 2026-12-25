"""Feeds and JSON lists as the Python core reads them, for tests/test_sources.cpp.

PYTHONPATH=src .venv/bin/python native/tools/make_feed_golden.py > native/tests/fixtures/source_feeds.json
"""

import json

from ghimera.source_feed_config import SourceFeedConfig
from ghimera.source_feed_parse import parse_feed

BASE = {
    "schema": "ghimera.source-feeds/1", "formats": ["rss", "atom", "sitemap", "json_feed"],
    "content_types": ["application/rss+xml", "application/atom+xml", "application/xml", "text/xml", "application/feed+json", "application/json"],
    "include_attachments": True, "worker_python": "/usr/bin/python3", "work_directory": "/tmp/feeds", "max_workers": 1, "timeout_seconds": 5.0, "cleanup_timeout_seconds": 1.0,
    "max_input_bytes": 20000, "max_output_bytes": 100000, "max_diagnostic_bytes": 1000, "max_entries": 20, "max_xml_nodes": 60, "max_xml_depth": 8,
    "max_text_chars": 5000, "max_field_chars": 2000, "max_links": 10,
}
MAPPING = {"relation": "result", "entries_path": ["data", "items"], "url_path": ["id"], "title_path": ["title"], "content_path": ["tags"], "date_path": ["at"], "id_path": ["id"], "url_template": "https://example.org/a/{value}"}
API = {**BASE, "formats": ["json_api"], "content_types": ["application/json"], "site_api": {
    "schema": "ghimera.site-api/1", "source_origins": ["https://example.org"], "title": "The list", "language": "en", "max_json_nodes": 60, "max_json_depth": 6,
    "mappings": [MAPPING, {"relation": "pagination", "entries_path": ["next/page"], "url_path": []}]}}
RSS = """<?xml version="1.0" encoding="utf-8"?><rss version="2.0" xml:base="https://example.org/feeds/"><channel><title>Ports &amp;amp; ships</title><language>en</language>
<item><title>First &lt;b&gt;port&lt;/b&gt;</title><link> one </link><description>&lt;p&gt;Said&lt;/p&gt;&lt;p&gt;today &amp;mdash; here&lt;/p&gt;&lt;script&gt;no()&lt;/script&gt;</description><pubDate>Mon, 01 Jan 2024 00:00:00 GMT</pubDate><guid>g1</guid>
<enclosure url="/files/a.mp3" type="audio/mpeg"/></item><item xml:base="sub/"><guid>https://example.org/two</guid><description/></item><item><guid isPermaLink="false">x</guid></item></channel></rss>"""
ATOM = """<feed xmlns="http://www.w3.org/2005/Atom" xml:lang="ja"><title type="html">&lt;i&gt;News&lt;/i&gt; of  ports</title><entry><title>A</title><id>urn:1</id><updated>2024-01-02T00:00:00Z</updated><link rel="enclosure" href="/f.pdf"/><link href="../a#part"/>
<summary type="xhtml"><div xmlns="http://www.w3.org/1999/xhtml">In <b>May</b></div></summary></entry><entry><title>B</title><content>All of it</content><published>2024-01-03</published></entry></feed>"""
SITEMAP = '<{0} xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><{1}><loc>https://example.org/{1}</loc><lastmod>2024-01-01</lastmod></{1}><{1}><loc> /two </loc></{1}></{0}>'
JSON = {"version": "https://jsonfeed.org/version/1.1", "title": "Ports", "items": [{"id": "1", "url": "https://example.org/1", "title": "One", "content_html": "<p>a</p>b", "date_modified": "2024", "attachments": [{"url": "/x"}]},
                                                                                {"id": "2", "external_url": "//other.example/2", "summary": "S", "extra": 1}]}
LIST = {"data": {"items": [{"id": 7, "title": "Seven", "tags": ["a", "b"], "at": None}, {"id": "a b/ä", "title": "Eight"}]}, "next/page": "/list?page=2"}

cases = [
    ("application/rss+xml", RSS, BASE), ("text/xml", "\ufeff" + ATOM, BASE), ("application/xml", SITEMAP.format("urlset", "url"), BASE), ("application/xml", SITEMAP.format("sitemapindex", "sitemap"), BASE),
    ("application/feed+json", json.dumps(JSON), BASE), ("application/json", json.dumps(LIST), API), ("application/rss+xml", RSS, {**BASE, "include_attachments": False}),
    # and what is refused
    ("application/rss+xml", RSS, {**BASE, "max_entries": 3}), ("application/rss+xml", RSS, {**BASE, "max_xml_nodes": 9}), ("application/rss+xml", RSS, {**BASE, "max_xml_depth": 3}), ("application/rss+xml", RSS, {**BASE, "max_input_bytes": 50}),
    ("application/rss+xml", '<!DOCTYPE rss [<!ENTITY a "b">]>' + RSS[38:], BASE), ("application/rss+xml", RSS.replace("utf-8", "latin-1", 1), BASE), ("application/rss+xml", RSS[:-6], BASE), ("application/xml", "<other/>", BASE),
    ("application/rss+xml", RSS.replace('version="2.0"', 'version="0.9"', 1).replace('<rss version="2.0"', '<rss version="0.9"'), BASE), ("application/json", "{\"version\": 1}", BASE), ("text/plain", RSS, BASE),
    ("application/json", '{"data": {"items": [], "items": []}}', API), ("application/json", '{"data": {"items": [{"id": 1.5}]}}', API), ("application/json", '{"data": {"items": [[[[1]]]]}}', {**API, "site_api": {**API["site_api"], "max_json_depth": 3}}),
    ("application/json", json.dumps({**JSON, "items": [{"id": 3}]}), BASE),
]
out = []
for content_type, raw, policy in cases:
    try:
        evidence = parse_feed(raw.encode(), "https://example.org/list/feed", content_type, SourceFeedConfig.model_validate(policy))
        said = {"evidence": json.loads(evidence.model_dump_json()), "title": evidence.reading_title, "text": evidence.text, "links": evidence.links}
    except ValueError:
        said = {"evidence": None}
    out.append({"content_type": content_type, "raw": raw, "policy": policy, **said})
print(json.dumps(out, ensure_ascii=False, separators=(",", ":")))
