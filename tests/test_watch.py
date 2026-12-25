"""Standing, scheduled, targeted collection (``ghimera.watch/1``, 0.4.18)."""

import asyncio
import io
import json
import zipfile
from collections.abc import Mapping
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path

import pytest
from pydantic import ValidationError

from ghimera.mcp_lead_config import McpLeadConfig
from ghimera.mcp_leads import McpLeadSearch
from ghimera.refusals import FetchFailure
from ghimera.research_types import SearchQuery, SearchRequest
from ghimera.search import GroundedSearch
from ghimera.watch import WatchRunner, next_page, run_watches
from ghimera.watch_command import main as watch_main
from ghimera.watch_dates import date_in_url, parse_date
from ghimera.watch_extract import extract_item, feed_entries
from ghimera.watch_fetch import FetchedResponse
from ghimera.watch_grounding import (
    GeminiGroundedSearch,
    GeminiGroundingConfig,
    RestLeadClient,
    grounding_from,
)
from ghimera.watch_pace import HostPacer, retry_after_seconds
from ghimera.watch_schedule import CronSchedule
from ghimera.watch_sink import DirectoryWatchSink
from ghimera.watch_state import WatchState, watch_discovery_prefix
from ghimera.watch_types import Extraction, WatchItem, WatchRobotsDecision, WatchSpec

LIST = """<html><head><base href="/"></head><body>
<a href="news/item/3">115.11.07 report three</a>
<a href="news/item/2">115.11.06 report two</a>
<a href="https://elsewhere.example/news/item/9">off-site</a>
<a href="news/item/1?print=1">print view</a>
<a href="news/list/1">1</a><a href="news/list/2">2</a><a href="news/list/9">last</a>
</body></html>"""
LIST2 = """<html><body><a href="/news/item/1">115.11.05 report one</a>
<a href="/news/list/1">1</a><a href="/news/list/3">3</a></body></html>"""
LIST3 = """<html><body><a href="/news/item/0">115.11.04 report zero</a></body></html>"""


def article(number: str, extra: str = "") -> bytes:
    return (
        f"<html><head><title>Site - Report {number}</title></head><body><nav>menu</nav>"
        f"<div class='info'><span class='date'>115.11.0{number}</span></div>"
        f"<div class='main'><p>Report {number} body.</p><p>{extra}</p>"
        f"<a href='/img/{number}.jpg'>map</a></div>"
        f"<div class='unit'>發布單位：新聞聯絡處</div></body></html>"
    ).encode()


def spec_toml(**over: object) -> dict[str, object]:
    site: dict[str, object] = {
        "site_id": "mil.daily",
        "hosts": ["www.example.gov"],
        "seeds": [{"url": "https://www.example.gov/news/list/1"}],
        "follow": [r"^https://www\.example\.gov/news/item/\d+$"],
        "paginate": [r"^https://www\.example\.gov/news/list/\d+$"],
        "item_id_pattern": r"/news/item/(?P<id>\d+)$",
        "max_pages_per_run": 3,
        "extraction": {
            "published": ["span.date"],
            "body": ["div.main"],
            "title_strip": ["^Site - "],
            "author_pattern": "發布單位：(?P<author>\\S+)",
            "timezone": "Asia/Taipei",
            "language": "zh-Hant",
        },
    }
    site.update(over.pop("site", {}))  # type: ignore[call-overload]
    raw: dict[str, object] = {
        "schema": "ghimera.watch/1",
        "watch_id": "mil",
        "title": "t",
        "record_source": "mil_daily",
        "schedule": "*/20 * * * *",
        "sites": [site],
        "pace": {"min_delay_seconds": 2.0, "max_delay_seconds": 3.0, "hourly_cap": 100},
    }
    raw.update(over)
    return raw


class Clock:
    def __init__(self) -> None:
        self.now = 1_800_000_000.0

    def __call__(self) -> float:
        return self.now

    async def sleep(self, seconds: float) -> None:
        self.now += seconds
        await asyncio.sleep(0)


class Site:
    """A fake origin: path -> (status, headers, body), with every request recorded."""

    def __init__(
        self, clock: Clock, pages: Mapping[str, tuple[int, dict[str, str], bytes]]
    ) -> None:
        self.clock, self.pages = clock, dict(pages)
        self.requests: list[tuple[str, dict[str, str], float]] = []
        self.active: dict[str, int] = {}
        self.overlap = False

    async def get(
        self,
        url: str,
        headers: Mapping[str, str],
        cookies: Mapping[str, str],
        *,
        timeout: float,
        max_bytes: int,
        max_redirects: int,
    ) -> FetchedResponse:
        host = url.split("/")[2]
        self.active[host] = self.active.get(host, 0) + 1
        if self.active[host] > 1:
            self.overlap = True
        self.requests.append(
            (url, dict(headers) | {f"cookie:{k}": v for k, v in cookies.items()}, self.clock.now)
        )
        await asyncio.sleep(0)
        await asyncio.sleep(0)
        self.active[host] -= 1
        status, head, body = self.pages.get(url, (404, {"content-type": "text/html"}, b"gone"))
        return FetchedResponse(url, url, status, head, body, 0.0)

    async def close(self) -> None:
        return None


HTML = {"content-type": "text/html; charset=utf-8"}
ROBOTS_OK = (
    200,
    {"content-type": "text/plain"},
    b"User-agent: *\nContent-Signal: ai-train=no\nAllow: /\n",
)


def origin(clock: Clock, **extra: tuple[int, dict[str, str], bytes]) -> Site:
    base = "https://www.example.gov"
    pages = {
        f"{base}/robots.txt": ROBOTS_OK,
        f"{base}/news/list/1": (200, HTML | {"etag": '"l1"'}, LIST.encode()),
        f"{base}/news/list/2": (200, HTML, LIST2.encode()),
        f"{base}/news/list/3": (200, HTML, LIST3.encode()),
        f"{base}/news/item/3": (200, HTML | {"etag": '"a3"'}, article("7")),
        f"{base}/news/item/2": (200, HTML, article("6")),
        f"{base}/news/item/1": (200, HTML, article("5")),
        f"{base}/news/item/0": (200, HTML, article("4")),
    }
    pages.update({f"{base}{path}": value for path, value in extra.items()})
    return Site(clock, pages)


def runner(tmp_path: Path, site: Site, clock: Clock) -> tuple[WatchRunner, WatchState]:
    state_dir = tmp_path / "state"
    tmp_path.mkdir(parents=True, exist_ok=True)
    state = WatchState(state_dir, create=True)
    pacer = HostPacer(state, clock=clock, sleep=clock.sleep)
    return WatchRunner(site, state, pacer, egress="node-1", clock=clock), state


def test_spec_refuses_unreasoned_overrides_and_cookies() -> None:
    with pytest.raises(ValidationError, match="robots override names its reason"):
        WatchSpec.model_validate(spec_toml(site={"robots": {"mode": "override"}}))
    with pytest.raises(ValidationError, match="says why"):
        WatchSpec.model_validate(spec_toml(site={"cookies": {"over18": "1"}}))
    with pytest.raises(ValidationError, match="follow patterns"):
        WatchSpec.model_validate(spec_toml(site={"follow": []}))
    with pytest.raises(ValidationError, match="five fields"):
        WatchSpec.model_validate(spec_toml(schedule="* * *"))
    with pytest.raises(ValidationError, match="selector"):
        WatchSpec.model_validate(spec_toml(site={"extraction": {"body": ["div[["]}}))
    spec = WatchSpec.model_validate(spec_toml())
    assert spec.digest() == WatchSpec.model_validate(spec_toml()).digest()
    assert spec.digest() != WatchSpec.model_validate(spec_toml(title="other")).digest()


def test_cron_and_dates() -> None:
    start = datetime(2026, 11, 7, 2, 7, tzinfo=UTC)
    assert CronSchedule.parse("*/20 * * * *").next_after(start) == start.replace(minute=20)
    assert CronSchedule.parse("5 7 * * *").next_after(start, "Asia/Taipei").hour == 23
    assert CronSchedule.parse("0 4 * * 1").next_after(start).day == 9
    assert CronSchedule.parse("0 0 1 * 1").next_after(start).day == 9  # day OR weekday
    for text, zone, iso in (
        ("115.11.07", "Asia/Taipei", "2026-11-07T00:00:00+08:00"),
        ("中華民國115年11月6日（星期五）", "Asia/Taipei", "2026-11-06T00:00:00+08:00"),
        ("令和８年１１月５日（木）", "Asia/Tokyo", "2026-11-05T00:00:00+09:00"),
        ("2026年11月05日 公表", "Asia/Tokyo", "2026-11-05T00:00:00+09:00"),
        ("2026-11-04 16:01", "Asia/Shanghai", "2026-11-04T16:01:00+08:00"),
        ("Sat Nov  7 09:12:33 2026", "Asia/Taipei", "2026-11-07T09:12:33+08:00"),
        ("Thu, 05 Nov 2026 12:40:03 GMT", "UTC", "2026-11-05T12:40:03+00:00"),
        ("2026-11-07T02:04:21Z", "Asia/Taipei", "2026-11-07T02:04:21+00:00"),
    ):
        parsed = parse_date(text, zone)
        assert parsed is not None and parsed.iso == iso, text
    assert parse_date("no date here") is None
    assert parse_date("Reported 13/45/2026") is None
    found = date_in_url("https://x.cn/xwfbh/202611/t20261104_12821443.htm", "Asia/Shanghai")
    assert found is not None and found.iso.startswith("2026-11-04")


def test_extraction_selectors_generic_feed_and_redaction() -> None:
    extraction = Extraction.model_validate(spec_toml()["sites"][0]["extraction"])  # type: ignore[index]
    got = extract_item(
        article("7"),
        "text/html",
        "https://www.example.gov/news/item/3",
        link_text="",
        date_hint="",
        extraction=extraction,
    )
    assert (got.method, got.title, got.author, got.language) == (
        "selectors",
        "Report 7",
        "新聞聯絡處",
        "zh-Hant",
    )
    assert got.published is not None and got.published.iso == "2026-11-07T00:00:00+08:00"
    assert got.body.splitlines()[0] == "Report 7 body." and "menu" not in got.body
    assert got.links == ("https://www.example.gov/img/7.jpg",)
    generic = extract_item(
        b"<html><head><meta property='og:title' content='Headline'>"
        b"<meta property='article:published_time' content='2026-11-06T10:00:00+09:00'>"
        b"</head><body><article><p>Some English text that is long enough to "
        b"detect its language reliably.</p></article></body></html>",
        "text/html",
        "https://news.example.com/a",
        link_text="",
        date_hint="",
        extraction=Extraction(),
    )
    assert generic.method == "generic" and generic.title == "Headline"
    assert generic.published is not None and generic.published.iso == "2026-11-06T10:00:00+09:00"
    redacting = Extraction(
        body=["div.main"], body_redact=[r"\b(?:\d{1,3}\.){3}\d{1,3}\b"], redact_with="[ip]"
    )
    shown = extract_item(
        b"<div class='main'>from 203.0.113.29 (Somewhere)</div>",
        "text/html",
        "https://x.example/a",
        link_text="",
        date_hint="",
        extraction=redacting,
    )
    assert shown.body == "from [ip] (Somewhere)"
    gb = (
        "<html><head><meta charset='gb2312'></head>"
        "<body><div class='main'>港口事务办公室</div></body></html>"
    )
    assert (
        extract_item(
            gb.encode("gb2312"),
            "text/html",
            "https://x.example/b",
            link_text="",
            date_hint="",
            extraction=Extraction(body=["div.main"]),
        ).body
        == "港口事务办公室"
    )
    atom = (
        b"<?xml version='1.0' encoding='utf-8'?><feed xmlns='http://www.w3.org/2005/Atom'>"
        b"<entry><title>T</title><link href='https://forum.example.test/b/1.html'/>"
        b"<published>2026-11-07T10:00:00+08:00</published></entry></feed>"
    )
    assert feed_entries(atom) == [
        ("https://forum.example.test/b/1.html", "T", "2026-11-07T10:00:00+08:00")
    ]
    with pytest.raises(ValueError, match="DTD"):
        feed_entries(b"<?xml version='1.0'?><!DOCTYPE x [<!ENTITY a 'b'>]><rss/>")


def test_authored_links_cover_all_selected_posts_and_keep_fragments() -> None:
    body = (
        b'<html><head><base href="https://evidence.example.test/reports/"></head><body>'
        b'<aside><a href="navigation">Outside the selected posts</a></aside>'
        b'<div class="post"><a href="brief?edition=2#summary">Opening citation</a></div>'
        b'<div class="post"><a href="brief?edition=2#methods">Reply citation</a>'
        b'<a href="brief?edition=2#summary">Quoted citation</a></div></body></html>'
    )
    got = extract_item(
        body,
        "text/html",
        "https://forum.example.test/thread",
        link_text="",
        date_hint="",
        extraction=Extraction(body=["div.post", "aside"], language="en"),
    )
    assert got.links == (
        "https://evidence.example.test/reports/brief?edition=2#summary",
        "https://evidence.example.test/reports/brief?edition=2#methods",
    )


def test_next_page_follows_the_declared_direction() -> None:
    links = ["https://s/list/1", "https://s/list/2", "https://s/list/3", "https://s/list/226"]
    assert next_page("https://s/list/1", links, "ascending") == "https://s/list/2"
    assert (
        next_page("https://s/list/", ["https://s/list/index_1.htm"], "ascending")
        == "https://s/list/index_1.htm"
    )
    ptt = ["https://p/bbs/B/index1.html", "https://p/bbs/B/index39121.html"]
    assert next_page("https://p/bbs/B/index.html", ptt, "descending") == ptt[1]
    assert (
        next_page(
            "https://p/bbs/B/index39121.html",
            [*ptt, "https://p/bbs/B/index39120.html"],
            "descending",
        )
        == "https://p/bbs/B/index39120.html"
    )


def test_first_run_catches_up_then_only_new_or_changed(tmp_path: Path) -> None:
    clock = Clock()
    site = origin(clock)
    run, state = runner(tmp_path, site, clock)
    spec = WatchSpec.model_validate(spec_toml())
    receipt, items = asyncio.run(run.run(spec, "r1"))
    # page 1 was all new, so page 2 was read; page 2 was all new, so page 3; then the cap
    assert [item.url.rsplit("/", 1)[1] for item in items] == ["3", "2", "1", "0"]
    assert receipt.items_new == 4 and receipt.list_pages == 3
    assert items[0].title == "Report 7" and items[0].version == 1 and items[0].change == "new"
    assert items[0].robots == "allowed" and items[0].content_signal == "ai-train=no"
    assert items[0].egress == "node-1" and items[0].spec_sha256 == spec.digest()
    assert all(item.record_source == "mil_daily" for item in items)
    assert not any("elsewhere" in url or "print" in url for url, _, _ in site.requests)
    ids = {item.url: item.item_id for item in items}

    # Second run: the list answers 304 to its validator; nothing is fetched or emitted.
    site.pages["https://www.example.gov/news/list/1"] = (304, HTML, b"")
    receipt, items = asyncio.run(run.run(spec, "r2"))
    assert items == [] and receipt.sites["mil.daily"]["list_not_modified"] == 1
    assert site.requests[-1][1].get("If-None-Match") == '"l1"'

    # Third run: a new report appears and report 3 changes; both are emitted, 3 as version 2.
    site.pages["https://www.example.gov/news/list/1"] = (
        200,
        HTML,
        LIST.replace(
            '<a href="news/item/3">', '<a href="news/item/4">x</a><a href="news/item/3">'
        ).encode(),
    )
    site.pages["https://www.example.gov/news/item/4"] = (200, HTML, article("8"))
    run_spec = WatchSpec.model_validate(spec_toml(site={"revisit_after_seconds": [60]}))
    clock.now += 120
    receipt, items = asyncio.run(run.run(run_spec, "r3"))
    by_url = {item.url.rsplit("/", 1)[1]: item for item in items}
    assert set(by_url) == {"4"}  # report 3 was revisited with its ETag and was unchanged
    site.pages["https://www.example.gov/news/item/3"] = (200, HTML, article("7", "updated"))
    state.save_item(
        "mil",
        "mil.daily:3",
        ids["https://www.example.gov/news/item/3"],
        "https://www.example.gov/news/item/3",
        "",
        "",
        "stale",
        1,
        clock.now - 600,
        changed=False,
        revisited=False,
    )
    state._db.execute(
        "UPDATE items SET revisits=0, first_seen=? WHERE item_key='mil.daily:3'", (clock.now - 600,)
    )
    receipt, items = asyncio.run(run.run(run_spec, "r4"))
    assert [(i.url.rsplit("/", 1)[1], i.version, i.change) for i in items] == [("3", 2, "changed")]
    assert items[0].item_id == ids["https://www.example.gov/news/item/3"]


def test_pace_one_request_per_host_jittered_and_capped(tmp_path: Path) -> None:
    clock = Clock()
    site = origin(clock)
    run, _ = runner(tmp_path, site, clock)
    two = WatchSpec.model_validate(
        spec_toml(
            sites=[
                spec_toml()["sites"][0],  # type: ignore[index]
                {**spec_toml()["sites"][0], "site_id": "mil.copy"},
            ]
        )
    )  # type: ignore[index]
    asyncio.run(run.run(two, "r1"))
    assert not site.overlap
    times = [at for url, _, at in site.requests]
    gaps = [b - a for a, b in zip(times, times[1:], strict=False)]
    assert all(gap >= 2.0 for gap in gaps)

    clock2 = Clock()
    capped_site = origin(clock2)
    (tmp_path / "cap").mkdir()
    capped, _ = runner(tmp_path / "cap", capped_site, clock2)
    spec = WatchSpec.model_validate(
        spec_toml(pace={"min_delay_seconds": 1.0, "max_delay_seconds": 1.0, "hourly_cap": 3})
    )
    receipt, items = asyncio.run(capped.run(spec, "r1"))
    assert len(capped_site.requests) == 3
    assert any(refusal.reason == "hourly_cap" for refusal in receipt.refusals)
    assert receipt.hosts[0].capped


def test_throttle_honors_retry_after_and_blocks_are_recorded_not_bypassed(tmp_path: Path) -> None:
    clock = Clock()
    site = origin(clock)
    site.pages["https://www.example.gov/news/item/2"] = (429, HTML | {"retry-after": "600"}, b"")
    site.pages["https://www.example.gov/news/item/1"] = (
        403,
        HTML,
        b"<html><title>Just a moment...</title><div class='cf-turnstile'></div></html>",
    )
    run, state = runner(tmp_path, site, clock)
    spec = WatchSpec.model_validate(
        spec_toml(pace={"min_delay_seconds": 1.0, "max_delay_seconds": 1.0, "max_retries": 1})
    )
    receipt, items = asyncio.run(run.run(spec, "r1"))
    reasons = {refusal.url.rsplit("/", 1)[1]: refusal.reason for refusal in receipt.refusals}
    assert reasons["2"] == "throttled"
    tries = [at for url, _, at in site.requests if url.endswith("/item/2")]
    assert len(tries) == 2 and tries[1] - tries[0] >= 600  # Retry-After longer than the backoff
    assert reasons["1"] == "blocked"
    assert state.host("www.example.gov").blocked_reason == "challenge_not_solved"
    # the block holds: the host is not asked again in this run or the next
    count = len(site.requests)
    receipt, items = asyncio.run(run.run(spec, "r2"))
    assert len(site.requests) == count and items == []
    assert receipt.hosts[0].blocked == "challenge_not_solved"
    assert retry_after_seconds("Wed, 21 Oct 2015 07:28:00 GMT", 0) is not None
    assert retry_after_seconds("soon", 0) is None


def test_robots_honored_unless_reasoned_override(tmp_path: Path) -> None:
    clock = Clock()
    deny = (200, {"content-type": "text/plain"}, b"User-agent: *\nDisallow: /\n")
    site = origin(clock, **{"/robots.txt": deny})
    run, _ = runner(tmp_path, site, clock)
    receipt, items = asyncio.run(run.run(WatchSpec.model_validate(spec_toml()), "r1"))
    assert items == [] and receipt.refusals[0].reason == "robots_disallowed"
    override = WatchSpec.model_validate(
        spec_toml(
            site={
                "robots": {
                    "mode": "override",
                    "reason": "public daily report",
                    "decided_by": "owner",
                }
            }
        )
    )
    receipt, items = asyncio.run(run.run(override, "r2"))
    assert items and all(
        item.robots == "overridden" and item.robots_reason == "public daily report"
        for item in items
    )


def test_backfill_cursor_walks_older_pages_across_runs(tmp_path: Path) -> None:
    clock = Clock()
    site = origin(clock)
    run, state = runner(tmp_path, site, clock)
    spec = WatchSpec.model_validate(
        spec_toml(site={"max_pages_per_run": 1, "backfill_pages_per_run": 1})
    )
    asyncio.run(run.run(spec, "r1"))
    assert state.cursor("mil", "mil.daily") == "https://www.example.gov/news/list/2"
    receipt, items = asyncio.run(run.run(spec, "r2"))
    assert [item.url.rsplit("/", 1)[1] for item in items] == ["1"]
    receipt, items = asyncio.run(run.run(spec, "r3"))
    assert [item.url.rsplit("/", 1)[1] for item in items] == ["0"]
    assert state.cursor("mil", "mil.daily") == ""


def test_index_seed_reads_each_named_file_once(tmp_path: Path) -> None:
    clock = Clock()
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w") as archive:
        archive.writestr(
            "g.csv",
            "a\tb\tc\td\thttps://www.example.gov/news/item/3\n"
            "a\tb\tc\td\thttps://other.example/x\n",
        )
    pointer = b"1 2 http://data.example.org/20261107.gkg.csv.zip\n3 4 http://data.example.org/x.export.zip\n"
    site = origin(clock)
    site.pages.update(
        {
            "http://data.example.org/lastupdate.txt": (
                200,
                {"content-type": "text/plain"},
                pointer,
            ),
            "http://data.example.org/robots.txt": (404, HTML, b""),
            "http://data.example.org/20261107.gkg.csv.zip": (200, {}, buffer.getvalue()),
        }
    )
    run, _ = runner(tmp_path, site, clock)
    spec = WatchSpec.model_validate(
        spec_toml(
            site={
                "hosts": [".example.gov", "data.example.org"],
                "follow": ["^https?://"],
                "seeds": [
                    {
                        "url": "http://data.example.org/lastupdate.txt",
                        "kind": "index",
                        "index_pointer_pattern": r"\.gkg\.csv\.zip$",
                    }
                ],
            }
        )
    )
    receipt, items = asyncio.run(run.run(spec, "r1"))
    assert [item.url for item in items] == ["https://www.example.gov/news/item/3"]
    site.pages["http://data.example.org/lastupdate.txt"] = (
        200,
        {"content-type": "text/plain"},
        pointer + b" ",
    )
    asyncio.run(run.run(spec, "r2"))
    assert sum(url.endswith(".gkg.csv.zip") for url, _, _ in site.requests) == 1


def test_index_reads_a_new_archive_while_an_older_article_is_held(tmp_path: Path) -> None:
    clock = Clock()
    site = origin(clock)
    pointer = "https://catalog.example.org/latest"
    first_file = "https://catalog.example.org/first.tsv"
    next_file = "https://catalog.example.org/next.tsv"
    held = "https://held.example.gov/news/item/1"
    ready = "https://www.example.gov/news/item/3"
    plain = {"content-type": "text/plain"}
    site.pages.update(
        {
            "https://catalog.example.org/robots.txt": (200, plain, b"User-agent: *\nAllow: /"),
            "https://held.example.gov/robots.txt": (200, plain, b"User-agent: *\nAllow: /"),
            pointer: (200, plain, first_file.encode()),
            first_file: (200, plain, held.encode()),
            next_file: (200, plain, ready.encode()),
            held: (403, HTML, b""),
        }
    )
    watch, state = runner(tmp_path, site, clock)
    spec = WatchSpec.model_validate(
        spec_toml(
            site={
                "hosts": [".example.gov", "catalog.example.org"],
                "follow": [r"/news/item/"],
                "max_items_per_run": 1,
                "seeds": [
                    {
                        "url": pointer,
                        "kind": "index",
                        "index_pointer_pattern": r"\.tsv$",
                        "index_url_column": 0,
                        "index_files_per_run": 1,
                    }
                ],
            },
        )
    )
    _, items = asyncio.run(watch.run(spec, "held"))
    assert not items and state.host("held.example.gov").blocked_reason
    site.pages[pointer] = (200, plain, next_file.encode())
    asyncio.run(watch.run(spec, "next-file"))
    _, (current,) = asyncio.run(watch.run(spec, "ready"))
    assert current.url == ready
    assert sum(request[0] == held for request in site.requests) == 1

    clock.now = state.host("held.example.gov").cooldown_until + 1
    site.pages[held] = (200, HTML, article("1"))
    _, (recovered,) = asyncio.run(watch.run(spec, "retry"))
    assert recovered.url == held and recovered.index_discovery is not None
    assert recovered.index_discovery.file_url == first_file
    assert sum(request[0] == first_file for request in site.requests) == 1
    assert not asyncio.run(watch.run(spec, "quiet"))[1]


@pytest.mark.parametrize("page_cap", [1, 2])
def test_mixed_index_and_feed_share_budgets_across_restart(tmp_path: Path, page_cap: int) -> None:
    clock = Clock()
    site = origin(clock)
    host = "https://www.example.gov"
    feed, pointer, archive = (f"{host}/{path}" for path in ("feed", "latest", "archive.tsv"))
    current, archived, next_article = (f"{host}/news/item/{n}" for n in (1, 2, 3))
    plain = {"content-type": "text/plain"}

    def show_feed(url: str, tag: str) -> None:
        row = f"<item><link>{url}</link><title>Feed article</title></item>" if url else ""
        body = f"<rss><channel>{row}</channel></rss>"
        site.pages[feed] = (
            200,
            {"content-type": "application/rss+xml", "etag": tag},
            body.encode(),
        )

    spec = WatchSpec.model_validate(
        spec_toml(
            site={
                "hosts": ["www.example.gov"],
                "follow": [r"/news/item/"],
                "max_pages_per_run": page_cap,
                "max_items_per_run": 1,
                "seeds": [
                    {"url": feed, "kind": "feed"},
                    {
                        "url": pointer,
                        "kind": "index",
                        "index_pointer_pattern": r"\.tsv$",
                        "index_url_column": 0,
                        "index_files_per_run": 1,
                    },
                ],
            }
        )
    )
    scope = (spec.watch_id, spec.sites[0].site_id)
    checked = watch_discovery_prefix(*scope) + feed
    site.pages[pointer] = (200, plain, archive.encode())
    site.pages[archive] = (200, plain, archived.encode())
    for i, url in enumerate((current, archived, next_article), start=1):
        site.pages[url] = (200, HTML, article(str(i)))
    show_feed(current, '"first"')

    watch, state = runner(tmp_path, site, clock)
    _, (first,) = asyncio.run(watch.run(spec, "first"))
    assert first.url == current
    assert sum(request[0] == pointer for request in site.requests) == page_cap - 1
    assert state.page(checked).etag == '"first"'
    state.close()

    show_feed(next_article, '"second"')
    watch, state = runner(tmp_path, site, clock)
    _, (old,) = asyncio.run(watch.run(spec, "archived"))
    assert old.url == archived and old.index_discovery.file_url == archive
    if page_cap == 2:
        assert state.page(checked).etag == '"second"'
        assert state.pending_watch_leads(*scope, 1) == [(next_article, "Feed article", "")]
        show_feed("", '"empty"')
    else:
        assert state.page(checked).etag == '"first"'
    state.close()
    watch, state = runner(tmp_path, site, clock)
    _, (second,) = asyncio.run(watch.run(spec, "second"))
    assert second.url == next_article
    assert state.page(checked).etag == ('"empty"' if page_cap == 2 else '"second"')
    assert sum(request[0] == archive for request in site.requests) == 1
    state.close()


@pytest.mark.parametrize("interrupt_run", [False, True])
def test_archive_spool_retries_a_staged_article_through_the_watch_command(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    interrupt_run: bool,
) -> None:
    from ghimera import watch_command, watch_sink

    clock = Clock()
    site = origin(clock)
    host = "https://www.example.gov"
    pointer, archive, item_url = (
        f"{host}{path}"
        for path in (
            "/latest",
            "/archive.tsv",
            "/news/item/3",
        )
    )
    plain = {"content-type": "text/plain"}
    site.pages[pointer] = (200, plain, archive.encode())
    site.pages[archive] = (200, plain, item_url.encode())
    spec = WatchSpec.model_validate(
        spec_toml(
            record_source="outlet_fetch",
            site={
                "seeds": [
                    {
                        "kind": "index",
                        "url": pointer,
                        "index_pointer_pattern": r"\.tsv$",
                        "index_url_column": 0,
                    }
                ],
            },
        )
    )
    monkeypatch.setattr(watch_command._Transports, "for_spec", lambda *_: site)
    monkeypatch.setattr(
        watch_command,
        "HostPacer",
        lambda state: HostPacer(
            state,
            clock=clock,
            sleep=clock.sleep,
        ),
    )
    monkeypatch.setattr(
        watch_command,
        "WatchRunner",
        lambda *args, **kwargs: WatchRunner(
            *args,
            **kwargs,
            clock=clock,
        ),
    )

    out = tmp_path / "out"
    out.mkdir()
    state_dir = tmp_path / "state"
    run_id = "archive-test"
    original_write = watch_sink._write_once
    original_site = WatchRunner._site

    def fail_receipt(path: Path, body: bytes) -> None:
        if path.name.endswith(".receipt.json"):
            raise OSError("fixture receipt write failed")
        original_write(path, body)

    async def fail_run(watch, run, spec_site):
        await original_site(watch, run, spec_site)
        raise RuntimeError("fixture run interrupted")

    with monkeypatch.context() as failed:
        if interrupt_run:
            failed.setattr(WatchRunner, "_site", fail_run)
        else:
            failed.setattr(watch_sink, "_write_once", fail_receipt)
        with pytest.raises(RuntimeError if interrupt_run else OSError, match="fixture"):
            asyncio.run(watch_command._run_once([spec], state_dir, out, "test", run_id))

    state = WatchState(state_dir)
    try:
        pending = state.archive_delivery(spec.watch_id)
        assert pending is not None and pending.complete == (not interrupt_run)
        (staged_payload,) = state.archive_delivery_items(spec.watch_id, run_id)
        staged = WatchItem.model_validate_json(staged_payload)
        assert staged.version == 1 and staged.index_discovery is not None
        assert staged.index_discovery.file_url == archive
        assert not state.pending_index_links(spec.watch_id, spec.sites[0].site_id, 1)
    finally:
        state.close()
    if interrupt_run:
        assert not list(out.rglob("*.items.jsonl"))
    else:
        (ready,) = out.rglob("*.items.jsonl")
        assert ready.read_text() == staged_payload + "\n"
    assert not list(out.rglob("*.receipt.json"))

    requests = len(site.requests)
    wrong_spool = tmp_path / "elsewhere"
    wrong_spool.mkdir()
    with pytest.raises(ValueError, match="original spool"):
        asyncio.run(watch_command._run_once([spec], state_dir, wrong_spool, "test", run_id))
    assert not list(wrong_spool.iterdir())
    assert asyncio.run(watch_command._run_once([spec], state_dir, out, "test", run_id)) == 0
    assert len(site.requests) == requests
    (recovered,) = out.rglob("*.items.jsonl")
    assert recovered.read_text() == staged_payload + "\n"
    (receipt,) = out.rglob("*.receipt.json")
    final = json.loads(receipt.read_text())
    assert final["items_new"] == 1 and final["run_id"] == run_id
    assert bool(final["refusals"]) is interrupt_run
    state = WatchState(state_dir)
    try:
        assert state.archive_delivery(spec.watch_id) is None
    finally:
        state.close()


def test_two_watches_share_hosts_and_the_sink_writes_atomic_batches(tmp_path: Path) -> None:
    clock = Clock()
    site = origin(clock)
    run, _ = runner(tmp_path, site, clock)
    first = WatchSpec.model_validate(spec_toml())
    second = WatchSpec.model_validate(spec_toml(watch_id="mil2", record_source="mil_two"))
    results = asyncio.run(run_watches(run, [first, second], "r1"))
    assert not site.overlap and all(items for _, items in results)
    out = tmp_path / "out"
    out.mkdir(mode=0o700)
    receipt = DirectoryWatchSink(out).write(*results[0])
    batch = out / receipt.items_file
    assert batch.stat().st_mode & 0o777 == 0o600
    lines = [WatchItem.model_validate(json.loads(line)) for line in batch.read_text().splitlines()]
    assert [line.item_id for line in lines] == [item.item_id for item in results[0][1]]
    assert (batch.parent / "mil.r1.receipt.json").exists()
    assert not list(out.rglob(".*.part"))


def test_command_check(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    path = tmp_path / "w.toml"
    path.write_text("""schema = "ghimera.watch/1"
watch_id = "w"
title = "t"
record_source = "w_src"
schedule = "*/10 * * * *"
[[sites]]
site_id = "s"
hosts = ["a.example"]
seeds = [{ url = "https://a.example/", kind = "item" }]
""")
    assert watch_main(["check", str(path)]) == 0
    shown = json.loads(capsys.readouterr().out)
    assert shown["watch_id"] == "w" and len(shown["spec_sha256"]) == 64


def test_on_demand_request_runs_once_with_the_watch_machinery(tmp_path: Path) -> None:
    from ghimera.watch_request import WatchRequest

    request = WatchRequest.model_validate(
        {
            "schema": "ghimera.watch-request/1",
            "request_id": "db-20261107-pla",
            "record_source": "mil_daily",
            "requested_by": "analyst@example",
            "reason": "missing MND",
            "urls": ["https://www.example.gov/news/item/3"],
            "lists": [
                {
                    "url": "https://www.example.gov/news/list/1",
                    "follow": [r"^https://www\.example\.gov/news/item/\d+$"],
                }
            ],
            "terms": ["report two"],
            "max_items": 10,
        }
    )
    spec = request.to_spec()
    assert spec.watch_id == "req-db-20261107-pla" and spec.sites[0].robots.mode == "honor"
    assert not spec.sites[0].cookies and spec.sites[0].terms == ("report two",)
    clock = Clock()
    site = origin(clock)
    run, _ = runner(tmp_path, site, clock)
    receipt, items = asyncio.run(run.run(spec, "r1"))
    assert sorted(item.url.rsplit("/", 1)[1] for item in items) == ["2", "3"]  # url + term match
    assert all(item.watch_id == "req-db-20261107-pla" for item in items)
    with pytest.raises(ValidationError, match="names who asked"):
        WatchRequest.model_validate({**request.model_dump(by_alias=True), "reason": " "})
    with pytest.raises(ValueError, match="urls or lists"):
        WatchRequest.model_validate(
            {**request.model_dump(by_alias=True), "urls": [], "lists": []}
        ).to_spec()


def test_request_command_refuses_a_source_the_node_does_not_serve(tmp_path: Path) -> None:
    path = tmp_path / "r.json"
    path.write_text(
        json.dumps(
            {
                "schema": "ghimera.watch-request/1",
                "request_id": "r1",
                "record_source": "other",
                "requested_by": "a",
                "reason": "b",
                "urls": ["https://a.example/x"],
            }
        )
    )
    (tmp_path / "out").mkdir(mode=0o700)
    with pytest.raises(ValueError, match="is not one of"):
        watch_main(
            [
                "request",
                str(path),
                "--state",
                str(tmp_path / "st"),
                "--out",
                str(tmp_path / "out"),
                "--allow-sources",
                "mil_daily",
            ]
        )


def test_index_windows_walk_back_from_the_newest_named_file() -> None:
    from ghimera.watch import index_windows
    from ghimera.watch_types import WatchSeed

    seed = WatchSeed(
        url="http://d.example/lastupdate.txt",
        kind="index",
        index_pointer_pattern="gkg",
        index_window_minutes=15,
        index_backfill_windows=2,
    )
    assert index_windows(seed, ["http://d.example/v2/20261107000000.gkg.csv.zip"]) == [
        "http://d.example/v2/20261107000000.gkg.csv.zip",
        "http://d.example/v2/20261106234500.gkg.csv.zip",
        "http://d.example/v2/20261106233000.gkg.csv.zip",
    ]


# ── 0.4.19: records seeds (official JSON calendars) ──

# An office's daily schedule as JSON: a BOM, ROC dates beside ISO ones, one row per day.
SCHEDULES = (
    "﻿"
    + json.dumps(
        [
            {
                "Sch_Date": "中華民國115年11月8日",
                "Sch_Content1": "14:00　「北港碼頭」開幕典禮;",
                "Sch_Content2": "無公開行程;",
                "Sch_Content3": "無公開行程;",
                "sDate": "2026-11-08T00:00:00",
            },
            {
                "Sch_Date": "中華民國115年11月7日",
                "Sch_Content1": "14:00　出席「港務年會」;",
                "Sch_Content2": "10:00　出席「渡輪安全日」記者會;",
                "Sch_Content3": "09:00～16:00 市政廳開放參觀;",
                "sDate": "2026-11-07T00:00:00",
            },
        ],
        ensure_ascii=False,
    )
).encode()
# A board's calendar as JSON.
BOARD_CALENDAR = json.dumps(
    {
        "code": "0",
        "message": "操作成功",
        "data": {
            "calendarList": [{"calendarId": 56, "date": "20261128", "title": "115年港區年度大會"}]
        },
    },
    ensure_ascii=False,
).encode()
JSON = {"content-type": "application/json; charset=utf-8"}


def calendar_spec() -> WatchSpec:
    return WatchSpec.model_validate(
        {
            "schema": "ghimera.watch/1",
            "watch_id": "calendar",
            "title": "t",
            "record_source": "calendar",
            "schedule": "5 */2 * * *",
            "pace": {"min_delay_seconds": 1.0, "max_delay_seconds": 1.0},
            "sites": [
                {
                    "site_id": "mayor.schedule",
                    "hosts": ["www.example.gov"],
                    "item_kind": "schedule_day",
                    "seeds": [
                        {
                            "url": "https://www.example.gov/open/schedules.json",
                            "kind": "records",
                            "records": {
                                "id": "{sDate}",
                                "title": "市政廳每日活動行程 {Sch_Date}",
                                "body": "市長：{Sch_Content1}\n副市長：{Sch_Content2}\n"
                                "市政廳：{Sch_Content3}",
                                "event_start": "sDate",
                                "organiser": "海港市政廳",
                            },
                        }
                    ],
                    "extraction": {"timezone": "Asia/Taipei", "language": "zh-Hant"},
                },
                {
                    "site_id": "board.calendar",
                    "hosts": ["board.example.gov"],
                    "item_kind": "meeting_calendar",
                    "seeds": [
                        {
                            "url": "https://board.example.gov/api/home/calendar",
                            "kind": "records",
                            "records": {
                                "path": "data.calendarList",
                                "id": "{calendarId}",
                                "title": "{title}",
                                "event_start": "date",
                                "organiser": "港務委員會",
                            },
                        }
                    ],
                    "extraction": {"timezone": "Asia/Taipei", "language": "zh-Hant"},
                },
            ],
        }
    )


def calendar_origin(clock: Clock) -> Site:
    site = origin(clock, **{"/open/schedules.json": (200, JSON, SCHEDULES)})
    site.pages["https://board.example.gov/robots.txt"] = ROBOTS_OK
    site.pages["https://board.example.gov/api/home/calendar"] = (200, JSON, BOARD_CALENDAR)
    return site


def test_specs_without_new_fields_keep_their_0418_digest_and_item_lines() -> None:
    # Computed by 0.4.18 (core-0418-watch afb1db2) for this spec: approvals pinned on
    # nodes stay valid when the node moves to 0.4.19.
    digest = "2988a9c2b1c90335922e7849b264cd2827b39f0fed2cd3998a649eecda535b14"
    assert WatchSpec.model_validate(spec_toml()).digest() == digest
    assert b'"records"' not in WatchSpec.model_validate(spec_toml()).canonical()
    with pytest.raises(ValidationError, match="names its records mapping"):
        WatchSpec.model_validate(
            spec_toml(site={"seeds": [{"url": "https://x.example/", "kind": "records"}]})
        )
    with pytest.raises(ValidationError, match="plain"):
        WatchSpec.model_validate(
            spec_toml(
                site={
                    "seeds": [
                        {
                            "url": "https://x.example/a.json",
                            "kind": "records",
                            "records": {"id": "{a!r}", "title": "{b}", "event_start": "c"},
                        }
                    ]
                }
            )
        )


def test_records_seed_makes_one_dated_item_per_record_then_only_changes(tmp_path: Path) -> None:
    clock = Clock()
    site = calendar_origin(clock)
    run, state = runner(tmp_path, site, clock)
    spec = calendar_spec()
    receipt, items = asyncio.run(run.run(spec, "r1"))
    assert receipt.refusals == () and receipt.items_new == 3
    by_start = {item.event_start: item for item in items}
    election = by_start["2026-11-28T00:00:00+08:00"]
    assert (election.title, election.organiser, election.item_kind, election.extraction) == (
        "115年港區年度大會",
        "港務委員會",
        "meeting_calendar",
        "records",
    )
    assert election.body == "2026-11-28 港務委員會：115年港區年度大會"
    assert election.url == "https://board.example.gov/api/home/calendar#56"
    assert election.published_at == "" and election.language == "zh-Hant"
    day = by_start["2026-11-08T00:00:00+08:00"]
    assert (
        day.body.splitlines()[0] == "2026-11-08 海港市政廳：市政廳每日活動行程 中華民國115年11月8日"
    )
    assert "市長：14:00　「北港碼頭」開幕典禮;" in day.body
    line = json.loads(day.line())
    assert line["event_start"] == "2026-11-08T00:00:00+08:00" and "event_end" not in line
    # one request per document, nothing fetched per record
    assert sorted(url for url, _, _ in site.requests if "robots" not in url) == [
        "https://board.example.gov/api/home/calendar",
        "https://www.example.gov/open/schedules.json",
    ]
    # an unchanged document emits nothing
    receipt, items = asyncio.run(run.run(spec, "r2"))
    assert items == [] and receipt.sites["board.calendar"]["list_unchanged"] == 1
    # the commission moves the date: the same item, next version; untouched records stay quiet
    moved = BOARD_CALENDAR.replace(b"20261128", b"20261129")
    site.pages["https://board.example.gov/api/home/calendar"] = (200, JSON, moved)
    receipt, items = asyncio.run(run.run(spec, "r3"))
    assert [(item.change, item.version, item.item_id) for item in items] == [
        ("changed", 2, election.item_id)
    ]
    assert items[0].event_start == "2026-11-29T00:00:00+08:00"


def test_records_refuse_by_name_and_a_capped_document_is_read_again(tmp_path: Path) -> None:
    clock = Clock()
    site = calendar_origin(clock)
    bad = json.dumps(
        {
            "data": {
                "calendarList": [
                    {"calendarId": 1, "date": "soon", "title": "x"},
                    {"calendarId": 2, "date": "20261201", "title": "a"},
                    {"calendarId": 3, "date": "20261202", "title": "b"},
                ]
            }
        }
    ).encode()
    site.pages["https://board.example.gov/api/home/calendar"] = (200, JSON, bad)
    site.pages["https://www.example.gov/open/schedules.json"] = (200, JSON, b"<html>")
    run, state = runner(tmp_path, site, clock)
    spec = calendar_spec()
    capped = spec.model_copy(
        update={"sites": (spec.sites[0], spec.sites[1].model_copy(update={"max_items_per_run": 1}))}
    )
    receipt, items = asyncio.run(run.run(capped, "r1"))
    reasons = {refusal.reason: refusal.detail for refusal in receipt.refusals}
    assert reasons["record_unreadable"] == "date 'soon' is not a date"
    assert reasons["list_unreadable"].startswith("not a JSON document")
    assert [item.title for item in items] == ["a"] and receipt.sites["board.calendar"][
        "deferred"
    ] == 1
    receipt, items = asyncio.run(run.run(capped, "r2"))  # not marked read: the rest comes now
    assert [item.title for item in items] == ["b"]


def test_a_4xx_on_robots_txt_is_absent_not_a_block_but_pages_still_block(tmp_path: Path) -> None:
    # Some CDNs answer /robots.txt "403 FORBIDDEN" to every client while the pages answer 200.
    clock = Clock()
    forbidden = (403, {"content-type": "text/plain"}, b"FORBIDDEN")
    site = origin(clock, **{"/robots.txt": forbidden})
    run, state = runner(tmp_path, site, clock)
    receipt, items = asyncio.run(run.run(WatchSpec.model_validate(spec_toml()), "r1"))
    assert items and receipt.refusals == () and state.host("www.example.gov").blocked_reason == ""
    # a challenge served on robots.txt is still a block, and so is a 403 on a page
    challenge = (403, HTML, b"<html><title>Just a moment...</title><div class='cf-turnstile'>")
    clock2 = Clock()
    site2 = origin(clock2, **{"/robots.txt": challenge})
    run2, state2 = runner(tmp_path / "b", site2, clock2)
    receipt, items = asyncio.run(run2.run(WatchSpec.model_validate(spec_toml()), "r1"))
    assert items == [] and state2.host("www.example.gov").blocked_reason == "challenge_not_solved"
    clock3 = Clock()
    site3 = origin(clock3, **{"/robots.txt": forbidden, "/news/item/2": (403, HTML, b"no")})
    run3, state3 = runner(tmp_path / "c", site3, clock3)
    receipt, _ = asyncio.run(run3.run(WatchSpec.model_validate(spec_toml()), "r1"))
    assert any(r.reason == "blocked" and r.url.endswith("/item/2") for r in receipt.refusals)
    assert state3.host("www.example.gov").blocked_reason == "http_403"


RUDE = WatchRobotsDecision.model_validate(
    {
        "schema": "ghimera.watch-robots/1",
        "mode": "recorded_override",
        "decision_id": "2026-11-07-watch-rude-mode",
        "decided_by": "owner",
        "reason": "public-interest collection; recorded on every overridden fetch",
        "rulings": ["2026-10-23 rude mode", "2026-11-07 rude mode by default"],
    }
)


def test_rude_mode_reads_past_robots_counts_and_records_it_but_blocks_still_hold(
    tmp_path: Path,
) -> None:
    clock = Clock()
    deny = (
        200,
        {"content-type": "text/plain"},
        b"User-agent: *\nContent-Signal: ai-train=no\nDisallow: /\n",
    )
    site = origin(clock, **{"/robots.txt": deny, "/news/item/1": (403, HTML, b"no")})
    state = WatchState(tmp_path / "state", create=True)
    pacer = HostPacer(state, clock=clock, sleep=clock.sleep)
    run = WatchRunner(site, state, pacer, egress="node-1", clock=clock, robots_decision=RUDE)
    receipt, items = asyncio.run(run.run(WatchSpec.model_validate(spec_toml()), "r1"))
    assert items and not any(r.reason == "robots_disallowed" for r in receipt.refusals)
    assert all(
        item.robots == "overridden"
        and item.robots_reason
        == "robots_override:2026-11-07-watch-rude-mode:owner:"
        "public-interest collection; recorded on every overridden fetch"
        and item.content_signal == "ai-train=no"
        for item in items
    )
    assert receipt.robots_decision == "2026-11-07-watch-rude-mode"
    asked = [url for url, _, _ in site.requests if not url.endswith("robots.txt")]
    held = [r for r in receipt.refusals if r.detail.startswith("host held blocked")]
    assert receipt.robots_overridden == {"www.example.gov": len(asked) + len(held)}
    # the decision is about robots only: a 403 page is still a block, held
    assert any(r.reason == "blocked" for r in receipt.refusals)
    assert json.loads(receipt.line())["robots_decision"] == "2026-11-07-watch-rude-mode"
    # without a decision the receipt line is what 0.4.18 wrote, with no robots keys
    plain, _ = asyncio.run(
        runner(tmp_path / "p", origin(Clock()), Clock())[0].run(
            WatchSpec.model_validate(spec_toml()), "r1"
        )
    )
    assert "robots_decision" not in json.loads(plain.line())
    with pytest.raises(ValidationError, match="names its id"):
        WatchRobotsDecision.model_validate(RUDE.model_dump(by_alias=True) | {"reason": " "})


# ── 0.4.19: a blocked site falls back on the web grounding ──


def grounding_answer(query: str, urls: list[tuple[str, str]]) -> dict[str, object]:
    """A search tool's answer under its REST envelope."""
    return {
        "data": {
            "governed": False,
            "query": query,
            "answer": "",
            "queries_used": [query],
            "engine": "gemini/grounding",
            "retrieved_at": "2026-11-07T07:00:00+00:00",
            "more_available": False,
            "notes": [],
            "leads": [
                {"lead_id": f"lead:{rank}", "title": title, "url": url, "snippet": "", "rank": rank}
                for rank, (url, title) in enumerate(urls, start=1)
            ],
        }
    }


@dataclass(frozen=True)
class FetchedAnswer:
    status_code: int
    content: bytes


class Posted:
    """A recorded HTTP answer for RestLeadClient: what was posted, and what came back."""

    def __init__(self, status: int, body: dict[str, object]) -> None:
        self.status, self.raw = status, json.dumps(body).encode()
        self.calls: list[tuple[str, object, dict[str, str]]] = []

    async def post(
        self, url: str, *, json: object, headers: dict[str, str], timeout: float
    ) -> FetchedAnswer:
        self.calls.append((url, json, headers))
        return FetchedAnswer(self.status, self.raw)


ENDPOINT = "https://search.example/api/v1/tools/web.search/invocations"
FORUM_QUERY = "12th Harbour Forum 2026 dates venue"


def grounding_for(answer: Posted) -> GroundedSearch:
    config = McpLeadConfig.model_validate(
        {"schema": "ghimera.mcp-leads/1", "endpoint": ENDPOINT, "tool_name": "web.search"}
    )
    return McpLeadSearch(config, RestLeadClient(ENDPOINT, "secret-bearer", session=answer))


def forum_spec() -> WatchSpec:
    return WatchSpec.model_validate(
        {
            "schema": "ghimera.watch/1",
            "watch_id": "calendar",
            "title": "t",
            "record_source": "calendar",
            "schedule": "25 */6 * * *",
            "pace": {"min_delay_seconds": 1.0, "max_delay_seconds": 1.0},
            "sites": [
                {
                    "site_id": "forum.events",
                    "hosts": ["forum.example"],
                    "seeds": [{"url": "https://forum.example/", "kind": "item"}],
                    "item_kind": "schedule_page",
                    "grounding": {"query": FORUM_QUERY, "max_hosts": 2, "max_pages": 3},
                }
            ],
        }
    )


def test_a_blocked_site_is_grounded_and_the_cited_hosts_are_read_with_provenance(
    tmp_path: Path,
) -> None:
    clock = Clock()
    page = (
        200,
        HTML,
        article("8", "The 12th Harbour Forum is held in Springfield on 16-18 November."),
    )
    sucuri = (307, HTML, b"<html><title>You are being redirected...</title>sucuri_cloudproxy_js")
    site = Site(
        clock,
        {
            "https://forum.example/robots.txt": ROBOTS_OK,
            "https://forum.example/": sucuri,
            "https://outlet.example/articles/1": page,
            "https://pco.example/a": page,
            "https://pco.example/b": (404, HTML, b"gone"),
            "https://fourth.example/c": page,
        },
    )
    answer = Posted(
        200,
        grounding_answer(
            FORUM_QUERY,
            [
                ("https://outlet.example/articles/1", "Outlet: Harbour Forum"),
                ("https://forum.example/x", "the blocked site itself"),
                ("https://pco.example/a", "PCO: summit schedule"),
                ("https://pco.example/b", "PCO: older"),
                ("https://fourth.example/c", "beyond max_hosts"),
            ],
        ),
    )
    state = WatchState(tmp_path / "state", create=True)
    pacer = HostPacer(state, clock=clock, sleep=clock.sleep)
    run = WatchRunner(
        site, state, pacer, clock=clock, robots_decision=RUDE, grounding=grounding_for(answer)
    )
    receipt, items = asyncio.run(run.run(forum_spec(), "r1"))
    assert receipt.grounded is not None
    (report,) = receipt.grounded
    assert (report.site_id, report.trigger, report.leads, report.hosts, report.pages) == (
        "forum.events",
        "item_unavailable: HTTP 307",
        5,
        ("outlet.example", "pco.example"),
        3,
    )
    assert [(item.url, item.citation_url) for item in items] == [
        ("https://outlet.example/articles/1", "https://outlet.example/articles/1"),
        ("https://pco.example/a", "https://pco.example/a"),
    ]
    first = items[0]
    assert (
        first.grounded_from,
        first.grounding_query,
        first.grounding_provider,
        first.site_id,
    ) == (
        "forum.events",
        FORUM_QUERY,
        "mcp/tools-call/1",
        "forum.events.grounded",
    )
    assert "16-18 November" in first.body
    assert not any(
        "fourth.example" in url or url == "https://forum.example/x" for url, _, _ in site.requests
    )
    # asked once, as the mission collector asks; the bearer only in its header
    (posted,) = answer.calls
    assert posted[0] == ENDPOINT and posted[1] == {"args": {"query": FORUM_QUERY, "limit": 8}}
    assert posted[2]["Authorization"] == "Bearer secret-bearer"
    assert "secret-bearer" not in receipt.line() and all(
        "secret-bearer" not in i.line() for i in items
    )
    # next run: the site is still blocked, the grounding is asked again, unchanged pages are quiet
    receipt, items = asyncio.run(run.run(forum_spec(), "r2"))
    assert items == [] and receipt.grounded is not None and len(answer.calls) == 2


def test_grounding_refuses_by_name_when_absent_or_failing(tmp_path: Path) -> None:
    clock = Clock()
    blocked = {
        "https://forum.example/robots.txt": ROBOTS_OK,
        "https://forum.example/": (412, HTML, b"precondition"),
    }
    run, _ = runner(tmp_path / "a", Site(clock, blocked), clock)
    receipt, items = asyncio.run(run.run(forum_spec(), "r1"))
    assert items == [] and receipt.grounded is not None
    assert receipt.grounded[0].refused == "grounding_unavailable"
    assert receipt.grounded[0].trigger == "item_unavailable: HTTP 412"
    clock2 = Clock()
    state = WatchState(tmp_path / "b", create=True)
    failing = WatchRunner(
        Site(clock2, blocked),
        state,
        HostPacer(state, clock=clock2, sleep=clock2.sleep),
        clock=clock2,
        grounding=grounding_for(Posted(502, {})),
    )
    receipt, _ = asyncio.run(failing.run(forum_spec(), "r1"))
    assert receipt.grounded is not None and receipt.grounded[0].refused == "search_unavailable"
    assert any(r.reason == "grounding_failed" for r in receipt.refusals)
    # a site that is read normally never asks the grounding
    clock3 = Clock()
    fine = {**blocked, "https://forum.example/": (200, HTML, article("9"))}
    quiet = Posted(200, grounding_answer(FORUM_QUERY, []))
    state3 = WatchState(tmp_path / "c", create=True)
    calm = WatchRunner(
        Site(clock3, fine),
        state3,
        HostPacer(state3, clock=clock3, sleep=clock3.sleep),
        clock=clock3,
        grounding=grounding_for(quiet),
    )
    receipt, items = asyncio.run(calm.run(forum_spec(), "r1"))
    assert items and receipt.grounded is None and quiet.calls == []


# A working-day calendar as CSV: a BOM, one row per day, a remark only on holidays.
WORKDAYS_CSV = (
    "﻿西元日期,星期,是否放假,備註\n"
    "20261009,五,2,補假\n20261010,六,2,開港日\n20261011,日,2,\n20261012,一,0,\n"
    "20261225,五,2,港慶日\n"
).encode()
# A board's announcements: lists inside a list.
BOARD_BULLETIN = json.dumps(
    {
        "code": "0",
        "data": {
            "bulletinList": [
                {
                    "name": "新聞稿",
                    "articleList": [
                        {
                            "articleId": 65456,
                            "title": "航道改善第22案，5場說明會11月12日登場",
                            "beginTime": "20261030134403",
                        }
                    ],
                },
                {
                    "name": "公告",
                    "articleList": [
                        {
                            "articleId": 64374,
                            "title": "115年碼頭開放地點公告",
                            "beginTime": "20260831085927",
                        }
                    ],
                },
            ]
        },
    },
    ensure_ascii=False,
).encode()


def test_csv_calendars_and_nested_announcement_lists(tmp_path: Path) -> None:
    clock = Clock()
    site = Site(
        clock,
        {
            "https://staff.example/robots.txt": ROBOTS_OK,
            "https://staff.example/115.csv": (
                200,
                {"content-type": "application/octet-stream"},
                WORKDAYS_CSV,
            ),
            "https://board.example.gov/robots.txt": ROBOTS_OK,
            "https://board.example.gov/api/home/bulletin": (200, JSON, BOARD_BULLETIN),
        },
    )
    spec = WatchSpec.model_validate(
        {
            "schema": "ghimera.watch/1",
            "watch_id": "calendar",
            "title": "t",
            "record_source": "calendar",
            "schedule": "5 3 * * *",
            "pace": {"min_delay_seconds": 1.0, "max_delay_seconds": 1.0},
            "sites": [
                {
                    "site_id": "staff.workdays",
                    "hosts": ["staff.example"],
                    "seeds": [
                        {
                            "url": "https://staff.example/115.csv",
                            "kind": "records",
                            "records": {
                                "format": "csv",
                                "id": "{西元日期}",
                                "title": "{備註}",
                                "body": "港務辦公日曆表：{備註}（是否放假：{是否放假}）",
                                "event_start": "西元日期",
                                "organiser": "港務人事處",
                                "require": ["備註"],
                            },
                        }
                    ],
                    "extraction": {"timezone": "Asia/Taipei", "language": "zh-Hant"},
                },
                {
                    "site_id": "board.announcements",
                    "hosts": ["board.example.gov"],
                    "seeds": [
                        {
                            "url": "https://board.example.gov/api/home/bulletin",
                            "kind": "records",
                            "records": {
                                "path": "data.bulletinList[].articleList",
                                "id": "{articleId}",
                                "title": "{title}",
                                "published": "beginTime",
                                "organiser": "港務委員會",
                            },
                        }
                    ],
                    "extraction": {"timezone": "Asia/Taipei", "language": "zh-Hant"},
                },
            ],
        }
    )
    run, _ = runner(tmp_path, site, clock)
    receipt, items = asyncio.run(run.run(spec, "r1"))
    assert receipt.refusals == () and receipt.sites["staff.workdays"]["records_skipped"] == 2
    days = {item.event_start: item.title for item in items if item.site_id == "staff.workdays"}
    assert days == {
        "2026-10-09T00:00:00+08:00": "補假",
        "2026-10-10T00:00:00+08:00": "開港日",
        "2026-12-25T00:00:00+08:00": "港慶日",
    }
    news = [item for item in items if item.site_id == "board.announcements"]
    assert [item.title for item in news] == [
        "航道改善第22案，5場說明會11月12日登場",
        "115年碼頭開放地點公告",
    ]
    first = news[0]
    assert first.event_start is None and "event_start" not in json.loads(first.line())
    assert first.published_at == "2026-10-30T13:44:03+08:00"
    assert first.body.startswith("2026-10-30 13:44 港務委員會：航道改善第22案")
    with pytest.raises(ValidationError, match="event_start, published, or both"):
        WatchSpec.model_validate(
            spec.model_dump(by_alias=True)
            | {
                "sites": [
                    {
                        "site_id": "x",
                        "hosts": ["x.example"],
                        "seeds": [
                            {
                                "url": "https://x.example/a.json",
                                "kind": "records",
                                "records": {"id": "{a}", "title": "{b}"},
                            }
                        ],
                    }
                ]
            }
        )


def test_an_item_seed_is_asked_again_every_run_and_a_change_is_its_next_version(
    tmp_path: Path,
) -> None:
    clock = Clock()
    url = "https://www.example.gov/calendar"
    site = origin(
        clock, **{"/calendar": (200, HTML | {"etag": '"c1"'}, article("1", "APEC 18 Nov"))}
    )
    spec = WatchSpec.model_validate(
        spec_toml(site={"seeds": [{"url": url, "kind": "item"}], "follow": [], "paginate": []})
    )
    run, _ = runner(tmp_path, site, clock)
    _, items = asyncio.run(run.run(spec, "r1"))
    assert [item.version for item in items] == [1]
    site.pages[url] = (304, HTML, b"")
    receipt, items = asyncio.run(run.run(spec, "r2"))
    assert items == [] and receipt.items_unchanged == 1
    assert [h for u, h, _ in site.requests if u == url][-1]["If-None-Match"] == '"c1"'
    site.pages[url] = (200, HTML | {"etag": '"c2"'}, article("1", "APEC 19 Nov"))
    _, items = asyncio.run(run.run(spec, "r3"))
    assert [(item.change, item.version) for item in items] == [("changed", 2)]


# ── 0.4.20: the platform's grounding provider called directly; requests under the decision ──

# Gemini generateContent with google_search, as its documented wire shape answers
# (candidates[0].groundingMetadata: webSearchQueries, groundingChunks[].web{uri,title}).
REDIRECT = "https://vertexaisearch.cloud.google.com/grounding-api-redirect/AUZIYQ"
GEMINI_ANSWER = {
    "candidates": [
        {
            "content": {
                "parts": [{"text": "The 12th Harbour Forum is in Springfield, 16-18 November."}]
            },
            "groundingMetadata": {
                "webSearchQueries": ["12th Harbour Forum 2026 Springfield dates"],
                "groundingChunks": [
                    {"web": {"uri": REDIRECT + "1", "title": "fixture notice"}},
                    {"web": {"uri": REDIRECT + "2", "title": "local"}},
                    {"web": {"uri": REDIRECT + "3", "title": "fixture notice"}},
                    {
                        "web": {
                            "uri": "https://outlet.example.test/public/updates/forum",
                            "title": "fixture outlet",
                        }
                    },
                ],
            },
        }
    ]
}


@dataclass(frozen=True)
class Headed:
    status_code: int
    headers: dict[str, str]


class GeminiWire:
    """Recorded answers: the generateContent POST, and one HEAD per grounding redirect."""

    def __init__(self, status: int, body: dict[str, object]) -> None:
        self.status, self.raw = status, json.dumps(body).encode()
        self.posts: list[tuple[str, object, dict[str, str]]] = []
        self.heads: list[tuple[str, bool]] = []
        self.locations = {
            REDIRECT + "1": "https://agenda.example.test/public/notices/harbour-forum",
            REDIRECT + "2": "http://10.0.0.5/internal",
            REDIRECT + "3": "https://agenda.example.test/public/notices/harbour-forum",
        }

    async def post(
        self, url: str, *, json: object, headers: dict[str, str], timeout: float
    ) -> FetchedAnswer:
        self.posts.append((url, json, headers))
        return FetchedAnswer(self.status, self.raw)

    async def head(self, url: str, *, allow_redirects: bool, timeout: float) -> Headed:
        self.heads.append((url, allow_redirects))
        return Headed(302, {"location": self.locations[url]})


def test_the_platforms_grounding_provider_is_called_directly_and_its_links_resolved() -> None:
    wire = GeminiWire(200, GEMINI_ANSWER)
    config = GeminiGroundingConfig.model_validate({"schema": "ghimera.gemini-grounding/1"})
    search = GeminiGroundedSearch(config, "platform-key", session=wire)
    request = SearchRequest(
        query=SearchQuery(text=FORUM_QUERY, question_ids=("watch",)),
        limit=8,
        max_bytes=1 << 20,
        timeout_seconds=30.0,
    )
    answer = asyncio.run(search.request(request))
    # the redirect is read, never followed; a private destination and a repeat are left out
    assert [hit.url for hit in answer.hits] == [
        "https://agenda.example.test/public/notices/harbour-forum",
        "https://outlet.example.test/public/updates/forum",
    ]
    assert all(not follow for _, follow in wire.heads) and len(wire.heads) == 3
    ((url, body, headers),) = wire.posts
    assert url.endswith("/v1beta/models/gemini-3.6-flash:generateContent")
    assert body["tools"] == [{"google_search": {}}]  # type: ignore[index]
    assert headers["x-goog-api-key"] == "platform-key" and "platform-key" not in url
    # a refusal names the status, never the key
    refused = GeminiGroundedSearch(config, "platform-key", session=GeminiWire(429, {}))
    with pytest.raises(FetchFailure) as caught:
        asyncio.run(refused.request(request))
    assert caught.value.code == "search_unavailable" and "429" in caught.value.detail
    assert "platform-key" not in caught.value.detail
    # an answer that did not search is not an empty result
    idle = GeminiGroundedSearch(config, "k", session=GeminiWire(200, {"candidates": [{}]}))
    with pytest.raises(FetchFailure, match="did not search"):
        asyncio.run(idle.request(request))


def test_the_binding_file_picks_the_provider_and_the_credential_from_the_environment(
    tmp_path: Path,
) -> None:
    gemini = tmp_path / "grounding.toml"
    gemini.write_text('schema = "ghimera.gemini-grounding/1"\n')
    search, how = grounding_from(gemini, {"GOOGLE_API_KEY": "k2"})
    assert isinstance(search, GeminiGroundedSearch) and how == "key from $GOOGLE_API_KEY"
    assert grounding_from(gemini, {}) == (None, "no key in $GEMINI_API_KEY or $GOOGLE_API_KEY")
    bound = tmp_path / "leads.toml"
    bound.write_text(
        f'schema = "ghimera.mcp-leads/1"\nendpoint = "{ENDPOINT}"\ntool_name = "web.search"\n'
    )
    search, how = grounding_from(bound, {"B": "bearer"}, "B")
    assert isinstance(search, McpLeadSearch) and how == "bearer from $B"


def test_on_demand_requests_run_under_the_decision_only_when_the_node_says_so(
    tmp_path: Path,
) -> None:
    from ghimera.watch_command import _Dispatch

    state = WatchState(tmp_path / "s", create=True)
    spec = WatchSpec.model_validate(spec_toml())
    off = _Dispatch(state, HostPacer(state), "node", RUDE)
    on = _Dispatch(state, HostPacer(state), "node", RUDE, None, True)
    assert off.runner(spec, standing=False)._decision is None
    assert on.runner(spec, standing=False)._decision is RUDE
    assert off.runner(spec)._decision is RUDE
