"""Run a standing watch once: collect only what is new or changed, at a fast human pace.

A run walks each site's seeds (list pages, feeds, index files, single items),
keeps the links that match the site's ``follow`` patterns and none of its
``stop`` patterns, and fetches only candidates it has not seen, or has seen
and is due to look at again (``revisit_after_seconds``). Every request is
conditional where a validator is held (ETag, Last-Modified); a 304 or an
identical content digest is ``unchanged`` and emits nothing. A new document is
``version`` 1; a changed one is the next version under the same ``item_id``.

Sites run concurrently; requests to one host are serialized by the shared
:class:`~ghimera.watch_pace.HostPacer`. Robots are read once per host per run
(an exact, reasoned override is recorded on every item it admits). A
throttle cools the host; a challenge, login, paywall or a 403/451 is recorded
as ``blocked`` and the host is left alone until the block expires. Nothing is
solved, bypassed or retried through another route.
"""

import asyncio
import hashlib
import re
import time
from collections.abc import Callable, Sequence
from contextlib import nullcontext
from dataclasses import dataclass, field
from functools import partial
from itertools import zip_longest
from typing import Literal
from urllib.parse import urlsplit, urlunsplit

from ghimera.http import html_barrier
from ghimera.refusals import GhimeraRefused
from ghimera.research_types import SearchQuery, SearchRequest
from ghimera.search import GroundedSearch
from ghimera.watch_dates import parse_date
from ghimera.watch_extract import (
    ExtractedItem,
    anchors,
    decode,
    extract_item,
    feed_entries,
    html_document,
    index_rows,
    language_of,
    pointer_urls,
)
from ghimera.watch_fetch import FetchedResponse, FetchError, WatchTransport
from ghimera.watch_grounding import GROUNDING_MAX_BYTES, GROUNDING_TIMEOUT_SECONDS
from ghimera.watch_pace import HostPacer, HostUnavailable, utc_iso
from ghimera.watch_records import EventRecord, missing, read_record, records_of
from ghimera.watch_state import (
    IndexLead,
    SeenItem,
    WatchState,
    index_pointer_key,
    watch_discovery_prefix,
)
from ghimera.watch_types import (
    Extraction,
    GroundingReport,
    HostReport,
    IndexDiscovery,
    RobotsPolicy,
    WatchItem,
    WatchRefusal,
    WatchRobotsDecision,
    WatchRunReceipt,
    WatchSeed,
    WatchSite,
    WatchSpec,
)

ROBOTS_AGENT = "ghimera"


def canonical_url(url: str) -> str:
    """Scheme and host lower-cased, default port and fragment dropped, query kept."""
    parts = urlsplit(url)
    host = (parts.hostname or "").lower()
    port = parts.port
    if port and not (
        (parts.scheme == "https" and port == 443) or (parts.scheme == "http" and port == 80)
    ):
        host = f"{host}:{port}"
    return urlunsplit((parts.scheme.lower(), host, parts.path or "/", parts.query, ""))


_PAGE_NUMBER = re.compile(r"(\d+)(?:\.[A-Za-z]+)?/?$")


def page_number(url: str) -> int | None:
    found = _PAGE_NUMBER.search(urlsplit(url).path)
    return int(found.group(1)) if found else None


def next_page(current: str, links: Sequence[str], order: str) -> str | None:
    """The list page after ``current``: the nearest page number in the site's paging direction.

    ``ascending`` (``index_1.htm``, ``/list/2`` follow the first page, which may carry no
    number: 0) or ``descending`` (PTT's ``index39121.html`` precedes ``index.html``, which
    carries none: the newest).
    """
    here = page_number(current)
    numbered = [(number, link) for link in links if (number := page_number(link)) is not None]
    if order == "ascending":
        start = here if here is not None else 0
        later = [pair for pair in numbered if pair[0] > start]
        return min(later)[1] if later else None
    earlier = [pair for pair in numbered if here is None or pair[0] < here]
    return max(earlier)[1] if earlier else None


_STAMP = re.compile(r"(?<!\d)(\d{14})(?!\d)")


def index_windows(seed: WatchSeed, pointers: Sequence[str]) -> list[str]:
    """The named index files, then (with a window) the earlier files of the same name pattern."""
    found: dict[str, None] = {}
    budget = 64 << 20

    def add(url: str) -> None:
        nonlocal budget
        if url not in found:
            budget -= len(url.encode())
            if budget < 0:
                raise ValueError("index windows exceed the byte limit")
            found[url] = None

    for pointer in pointers:
        add(pointer)
    if not seed.index_window_minutes or not seed.index_backfill_windows:
        return list(found)
    from datetime import datetime, timedelta

    for pointer in tuple(found):
        stamp = _STAMP.search(pointer.rsplit("/", 1)[-1])
        if stamp is None:
            continue
        try:
            newest = datetime.strptime(stamp.group(1), "%Y%m%d%H%M%S")
        except ValueError:
            continue
        for step in range(1, seed.index_backfill_windows + 1):
            earlier = newest - timedelta(minutes=step * seed.index_window_minutes)
            head, tail = pointer.rsplit("/", 1)
            add(f"{head}/{tail.replace(stamp.group(1), f'{earlier:%Y%m%d%H%M%S}')}")
    return list(found)


def index_file_allowed(site: WatchSite, pointer: str, url: str) -> bool:
    try:
        address = urlsplit(url)
        host = address.hostname or ""
        return (
            address.scheme in {"http", "https"}
            and address.username is None
            and bool(host)
            and address.port != 0
            and (host == urlsplit(pointer).hostname or site.allows(host))
        )
    except ValueError:
        return False


def index_article_key(site: WatchSite, url: str) -> str | None:
    """Return the stable key of an in-scope, well-formed archive lead."""
    try:
        address = urlsplit(url)
        if (
            address.scheme not in {"http", "https"}
            or not site.allows(address.hostname or "")
            or address.username is not None
            or address.port == 0
        ):
            return None
        if (
            not any(re.search(pattern, url) for pattern in site.follow)
            or any(re.search(pattern, url) for pattern in site.stop)
            or (site.terms and not any(term.lower() in url.lower() for term in site.terms))
        ):
            return None
        return item_key(site, url)
    except ValueError:
        return None


def item_key(site: WatchSite, url: str) -> str:
    if site.item_id_pattern:
        found = re.search(site.item_id_pattern, url)
        if found and found.group("id"):
            return f"{site.site_id}:{found.group('id')}"
    return f"{site.site_id}:{canonical_url(url)}"


def item_identity(spec: WatchSpec, key: str) -> str:
    digest = hashlib.sha256(f"{spec.watch_id}\n{key}".encode()).hexdigest()[:32]
    return f"{spec.record_source}.{spec.watch_id}.{digest}"


def _resumable_discovery(spec: WatchSpec, site: WatchSite) -> bool:
    return any(
        seed.kind == "feed" or (seed.kind == "list" and spec.record_source in ("forum_web", "ptt"))
        for seed in site.seeds
    )


def content_digest(title: str, published_at: str, body: str) -> str:
    normal = "\n".join((" ".join(title.split()), published_at, " ".join(body.split())))
    return hashlib.sha256(normal.encode()).hexdigest()


@dataclass(frozen=True)
class _Grounded:
    """Where a grounded page came from: the blocked site, the query, the cited page."""

    blocked_site: str
    query: str
    citation_url: str
    provider: str


#: Refusals that mean a site would not let us read it this run (a 404 or 410 does not).
_BLOCKING = ("blocked", "fetch_failed", "throttled")
_UNAVAILABLE = ("item_unavailable", "list_unavailable")


def blocked_trigger(site: WatchSite, refusals: Sequence[WatchRefusal]) -> str:
    """The first refusal on the site's own hosts that blocked it, as ``reason: detail``."""
    seeds = {urlsplit(seed.url).hostname for seed in site.seeds}
    for refusal in refusals:
        if not (site.allows(refusal.host) or refusal.host in seeds):
            continue
        if refusal.reason in _BLOCKING or (
            refusal.reason in _UNAVAILABLE and refusal.detail not in ("HTTP 404", "HTTP 410")
        ):
            return f"{refusal.reason}: {refusal.detail}"[:300]
    return ""


@dataclass
class _Robots:
    allowed: Callable[[str], bool]
    content_signal: str
    status: str
    read_at: float = 0.0


ROBOTS_TTL_SECONDS = 3600.0


def _content_signal(text: str) -> str:
    """The ``Content-Signal`` of the ``User-agent: *`` group, verbatim, else empty."""
    agents: list[str] = []
    in_rules = False
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line or ":" not in line:
            continue
        name, value = (part.strip() for part in line.split(":", 1))
        name = name.lower()
        if name == "user-agent":
            if in_rules:
                agents = []
                in_rules = False
            agents.append(value)
        else:
            in_rules = True
            if name == "content-signal" and "*" in agents:
                return value
    return ""


@dataclass
class _Run:
    spec: WatchSpec
    run_id: str
    egress: str
    archive_delivery: bool = False
    hosts: dict[str, HostReport] = field(default_factory=dict)
    refusals: list[WatchRefusal] = field(default_factory=list)
    items: list[WatchItem] = field(default_factory=list)
    list_pages: int = 0
    candidates: int = 0
    skipped_known: int = 0
    unchanged: int = 0
    sites: dict[str, dict[str, int]] = field(default_factory=dict)
    overridden: dict[str, int] = field(default_factory=dict)

    def host(self, name: str) -> HostReport:
        if name not in self.hosts:
            self.hosts[name] = HostReport(host=name)
        return self.hosts[name]

    def bump(self, name: str, **changes: object) -> None:
        current = self.host(name)
        values = current.model_dump()
        for key, value in changes.items():
            if isinstance(value, int) and not isinstance(value, bool) and key != "last_status":
                values[key] = values[key] + value
            else:
                values[key] = value
        self.hosts[name] = HostReport(**values)

    def refuse(self, url: str, reason: str, detail: str = "") -> None:
        self.refusals.append(
            WatchRefusal(
                url=url, host=urlsplit(url).hostname or "", reason=reason, detail=detail[:300]
            )
        )

    def count(self, site: WatchSite, key: str) -> None:
        bucket = self.sites.setdefault(site.site_id, {})
        bucket[key] = bucket.get(key, 0) + 1


class WatchRunner:
    """Runs watches against one transport, one state store and one pacer."""

    def __init__(
        self,
        transport: WatchTransport,
        state: WatchState,
        pacer: HostPacer,
        *,
        egress: str = "",
        clock: Callable[[], float] = time.time,
        robots_decision: WatchRobotsDecision | None = None,
        grounding: GroundedSearch | None = None,
        grounding_timeout_seconds: float = GROUNDING_TIMEOUT_SECONDS,
    ) -> None:
        self._transport = transport
        self._decision = robots_decision
        self._grounding = grounding
        self._grounding_timeout = grounding_timeout_seconds
        self._state = state
        self._pacer = pacer
        self._egress = egress
        self._clock = clock
        self._robots: dict[str, _Robots] = {}
        self._robots_locks: dict[str, asyncio.Lock] = {}

    async def run(
        self,
        spec: WatchSpec,
        run_id: str,
        *,
        spool_root: str | None = None,
    ) -> tuple[WatchRunReceipt, list[WatchItem]]:
        started = self._clock()
        archive_delivery = spool_root is not None and any(
            any(seed.kind == "index" for seed in site.seeds)
            or (
                _resumable_discovery(spec, site)
                and self._state.pending_watch_leads(spec.watch_id, site.site_id, 1)
            )
            for site in spec.sites
        )
        run = _Run(spec, run_id, self._egress, archive_delivery=archive_delivery)
        if archive_delivery and spool_root is not None:
            self._state.start_archive_delivery(
                spec.watch_id,
                run_id,
                spool_root,
                self._receipt(run, started).line(),
            )
        sites = [asyncio.create_task(self._site(run, site)) for site in spec.sites]
        try:
            await asyncio.gather(*sites)
        except BaseException:
            # Recovery may write the staged run as soon as this call returns.
            for task in sites:
                task.cancel()
            await asyncio.gather(*sites, return_exceptions=True)
            raise
        grounded: list[GroundingReport] = []
        for site in spec.sites:
            trigger = blocked_trigger(site, run.refusals) if site.grounding else ""
            if trigger:
                grounded.append(await self._fallback(run, site, trigger))
        receipt = self._receipt(run, started, tuple(grounded))
        if archive_delivery:
            self._state.complete_archive_delivery(spec.watch_id, run_id, receipt.line())
        return receipt, run.items

    def _receipt(
        self,
        run: _Run,
        started: float,
        grounded: tuple[GroundingReport, ...] = (),
    ) -> WatchRunReceipt:
        spec = run.spec
        newest = max((item.published_at for item in run.items if item.published_at), default="")
        return WatchRunReceipt(
            run_id=run.run_id,
            watch_id=spec.watch_id,
            spec_sha256=spec.digest(),
            record_source=spec.record_source,
            egress=self._egress,
            started_at=utc_iso(started),
            finished_at=utc_iso(self._clock()),
            list_pages=run.list_pages,
            candidates=run.candidates,
            skipped_known=run.skipped_known,
            items_new=sum(1 for item in run.items if item.change == "new"),
            items_changed=sum(1 for item in run.items if item.change == "changed"),
            items_unchanged=run.unchanged,
            newest_published_at=newest,
            sites=run.sites,
            hosts=tuple(sorted(run.hosts.values(), key=lambda report: report.host)),
            refusals=tuple(run.refusals),
            robots_decision=self._decision.decision_id if self._decision else None,
            robots_overridden=dict(sorted(run.overridden.items())) if self._decision else None,
            grounded=grounded or None,
        )

    # ── fetch with pace, robots and blocks ──

    async def _robots_for(self, run: _Run, site: WatchSite, url: str) -> _Robots:
        parts = urlsplit(url)
        origin = f"{parts.scheme}://{parts.netloc}"
        lock = self._robots_locks.setdefault(origin, asyncio.Lock())
        async with lock:
            held = self._robots.get(origin)
            if held is not None and self._clock() - held.read_at < ROBOTS_TTL_SECONDS:
                return held
            from protego import Protego

            robots_url = origin + "/robots.txt"
            response = await self._paced(run, site, robots_url, {}, robots=False, robots_txt=True)
            if response is None:
                entry = _Robots(lambda _url: False, "", "unreachable")
            elif response.status >= 500:
                entry = _Robots(lambda _url: False, "", f"http_{response.status}")
            elif response.status >= 400 or response.content_type == "text/html":
                entry = _Robots(lambda _url: True, "", "absent")
            else:
                text = response.body.decode("utf-8", errors="replace")
                parsed = Protego.parse(text)
                entry = _Robots(
                    lambda target: bool(parsed.can_fetch(target, ROBOTS_AGENT)),
                    _content_signal(text),
                    "read",
                )
            entry.read_at = self._clock()
            self._robots[origin] = entry
            return entry

    async def _paced(
        self,
        run: _Run,
        site: WatchSite,
        url: str,
        headers: dict[str, str],
        *,
        robots: bool = True,
        robots_txt: bool = False,
    ) -> FetchedResponse | None:
        spec = run.spec
        host = urlsplit(url).hostname or ""
        reason = self._pacer.available(host)
        if reason:
            run.bump(host, blocked=reason)
            run.refuse(url, "blocked", f"host held blocked: {reason}")
            return None
        cookies = site.cookies if site.allows(host) else {}
        for attempt in range(spec.pace.max_retries + 1):
            try:
                async with self._pacer.slot(host, spec.pace):
                    response = await self._transport.get(
                        url,
                        headers,
                        cookies,
                        timeout=spec.timeout_seconds,
                        max_bytes=spec.max_body_bytes,
                        max_redirects=spec.max_redirects,
                    )
            except HostUnavailable as unavailable:
                if unavailable.reason == "hourly_cap":
                    run.bump(host, capped=True)
                    run.refuse(
                        url, "hourly_cap", f"{spec.pace.hourly_cap} requests in the last hour"
                    )
                else:
                    run.bump(host, blocked=unavailable.reason)
                    run.refuse(url, "blocked", unavailable.reason)
                return None
            except FetchError as error:
                run.bump(host, requests=1, errors=1)
                if attempt < spec.pace.max_retries and not str(error).startswith("guard"):
                    continue
                run.refuse(url, "fetch_failed", str(error))
                return None
            run.bump(host, requests=1, last_status=response.status)
            final_host = urlsplit(response.final_url).hostname or ""
            if final_host != host and not site.allows(final_host) and robots:
                run.refuse(url, "out_of_scope", f"redirected to {response.final_url}")
                return None
            if response.status in spec.pace.throttle_statuses:
                waited = self._pacer.throttled(
                    host, spec.pace, attempt, response.headers.get("retry-after", "")
                )
                run.bump(host, throttled=1)
                if attempt < spec.pace.max_retries:
                    continue
                run.refuse(url, "throttled", f"HTTP {response.status}; cooled {waited:.0f}s")
                return None
            barrier = html_barrier(response.content_type, response.body[:200_000])
            if robots_txt and barrier is None and 400 <= response.status < 500:
                # RFC 9309 §2.3.1.3: a 4xx on robots.txt means the file is unavailable and
                # the crawler may access the site; it is not a block of the site's pages
                # (some CDNs answer 403 on /robots.txt while serving pages).
                # A 401/403/451 or a challenge on any page is still a block, held below.
                return response
            if response.status in (401, 403, 407, 451) or barrier is not None:
                why = str(barrier) if barrier is not None else f"http_{response.status}"
                self._pacer.blocked(host, spec.pace, why, response.status)
                run.bump(host, blocked=why)
                run.refuse(
                    url, "blocked", f"{why} (HTTP {response.status}); recorded, not bypassed"
                )
                return None
            if response.status >= 500 and attempt < spec.pace.max_retries:
                continue
            if response.status == 304:
                run.bump(host, not_modified=1)
            return response
        return None

    async def _get(
        self, run: _Run, site: WatchSite, url: str, headers: dict[str, str]
    ) -> tuple[FetchedResponse | None, _Robots | None]:
        host = urlsplit(url).hostname or ""
        if not site.allows(host) and host not in {urlsplit(s.url).hostname for s in site.seeds}:
            run.refuse(url, "out_of_scope", "host is not one of the site's hosts")
            return None, None
        rules = await self._robots_for(run, site, url)
        if site.robots.mode == "honor" and not rules.allowed(url):
            if self._decision is None:
                run.refuse(url, "robots_disallowed", f"robots {rules.status}")
                return None, rules
            run.overridden[host] = run.overridden.get(host, 0) + 1
        return await self._paced(run, site, url, headers), rules

    # ── one site ──

    async def _candidates(
        self,
        run: _Run,
        site: WatchSite,
        checkpoints: list[Callable[[], None]] | None = None,
        *,
        index_first: bool = False,
    ) -> list[tuple[str, str, str]]:
        """(url, link text, date text) in seed order, newest-first as the pages give them."""
        spec = run.spec
        scope = (spec.watch_id, site.site_id)
        found: dict[str, tuple[str, str, str]] = {}
        queue: list[tuple[WatchSeed, str, bool]] = [(seed, seed.url, False) for seed in site.seeds]
        if checkpoints is not None:
            queue.sort(key=lambda entry: (entry[0].kind == "index") != index_first)

        def checkpoint(write: Callable[[], None]) -> None:
            if checkpoints is None:
                write()
            else:
                checkpoints.append(write)

        save_cursor = partial(self._state.set_cursor, spec.watch_id, site.site_id)
        pages = 0
        visited: set[str] = set()
        backfill_left = site.backfill_pages_per_run
        cursor = self._state.cursor(spec.watch_id, site.site_id) if backfill_left else None
        if cursor:
            seed0 = next(seed for seed in site.seeds if seed.kind == "list")
            queue.append((seed0, cursor, True))
        while queue:
            seed, url, backfill = queue.pop(0)
            if url in visited:
                continue
            if checkpoints is not None and seed.kind == "records":
                continue  # Records use their own discovery path.
            if (
                checkpoints is not None
                and seed.kind != "index"
                and self._state.watch_frontier_full(*scope)
            ):
                run.count(site, "watch_frontier_full")
                continue
            if backfill:
                if backfill_left <= 0:
                    continue
                backfill_left -= 1
            else:
                if pages >= site.max_pages_per_run:
                    continue
                pages += 1
            visited.add(url)
            if seed.kind == "item":
                if url not in found:
                    lead = found[url] = (url, "", "")
                    if checkpoints is not None:
                        self._state.queue_watch_leads(*scope, [lead], self._clock())
                continue
            if seed.kind == "records":
                continue  # read by _records: the document is the items, not a list of links
            page_key = index_pointer_key(*scope, url) if seed.kind == "index" else url
            if checkpoints is not None and seed.kind != "index":
                page_key = watch_discovery_prefix(*scope) + url
            held = self._state.page(page_key)
            headers: dict[str, str] = {}
            if held and not backfill:
                if held.etag:
                    headers["If-None-Match"] = held.etag
                if held.last_modified:
                    headers["If-Modified-Since"] = held.last_modified
            response, _rules = await self._get(run, site, url, headers)
            if response is None:
                continue
            run.list_pages += 1
            run.count(site, "list_pages")
            if response.status == 304:
                run.count(site, "list_not_modified")
                continue
            if response.status != 200 or (seed.kind == "index" and response.truncated):
                detail = "index pointer exceeded the byte limit" if response.truncated else ""
                run.refuse(url, "list_unavailable", detail or f"HTTP {response.status}")
                continue
            body_sha = hashlib.sha256(response.body).hexdigest()
            unchanged = held and held.body_sha256 == body_sha and not backfill
            if seed.kind == "index" and not unchanged:
                text = decode(response.body, response.headers.get("content-type", ""))
                named = pointer_urls(text, seed.index_pointer_pattern)
                try:
                    files = index_windows(seed, named)
                except (ValueError, OverflowError) as error:
                    run.refuse(url, "list_unreadable", str(error))
                    continue
                named_urls = set(named)
                self._state.queue_index_files(
                    spec.watch_id,
                    site.site_id,
                    url,
                    (
                        (file, file in named_urls)
                        for file in files
                        if index_file_allowed(site, seed.url, file)
                    ),
                )
            save_page = partial(
                self._state.save_page,
                page_key,
                response.headers.get("etag", ""),
                response.headers.get("last-modified", ""),
                body_sha,
                self._clock(),
            )
            if seed.kind == "index" or checkpoints is None:
                save_page()
            if unchanged:
                run.count(site, "list_unchanged")
                continue
            if seed.kind == "index":
                continue  # the durable file queue is drained even on a 304 or a refused pointer
            try:
                links = self._links(seed, response)
            except ValueError as error:
                run.refuse(url, "list_unreadable", str(error))
                continue
            if checkpoints is not None:
                checkpoint(save_page)
            page_new: list[str] = []
            page_next: list[str] = []
            for target, text, date_text in links:
                if any(re.search(pattern, target) for pattern in site.stop):
                    continue
                address = urlsplit(target)
                host = address.hostname or ""
                if checkpoints is not None:
                    try:
                        if (
                            address.scheme not in {"http", "https"}
                            or address.username is not None
                            or address.port == 0
                        ):
                            continue
                    except ValueError:
                        continue
                wanted = not site.terms or any(
                    term.lower() in f"{text} {target}".lower() for term in site.terms
                )
                if (
                    any(re.search(pattern, target) for pattern in site.follow)
                    and site.allows(host)
                    and wanted
                ):
                    if target not in found:
                        found[target] = (target, text, date_text)
                        page_new.append(target)
                elif any(re.search(pattern, target) for pattern in site.paginate) and site.allows(
                    host
                ):
                    page_next.append(target)
            if page_new:
                if checkpoints is not None:
                    self._state.queue_watch_leads(
                        *scope, (found[target] for target in page_new), self._clock()
                    )
                keys = [item_key(site, target) for target in page_new]
                unseen = len(keys) - len(self._state.known_keys(spec.watch_id, keys))
            else:
                unseen = 0
            following = next_page(url, page_next, site.paginate_order)
            if following in visited:
                following = None
            if backfill:
                checkpoint(partial(save_cursor, following or ""))
                if following:
                    queue.append((seed, following, True))
            elif page_new and unseen == len(page_new) and following:
                # Every link on this page is new: there may be more behind it. Catch up.
                queue.append((seed, following, False))
                if site.backfill_pages_per_run and cursor is None:
                    checkpoint(partial(save_cursor, following))
        return list(found.values())

    def _links(self, seed: WatchSeed, response: FetchedResponse) -> list[tuple[str, str, str]]:
        if seed.kind == "feed":
            return feed_entries(response.body)
        doc = html_document(decode(response.body, response.headers.get("content-type", "")))
        return [(url, text, text) for url, text in anchors(doc, response.final_url)]

    async def _read_indexes(self, run: _Run, site: WatchSite) -> list[IndexLead]:
        watch, site_id = run.spec.watch_id, site.site_id
        state = self._state
        pending = [
            (attempted, unnamed, row_id, url, seed)
            for seed in site.seeds
            if seed.kind == "index"
            for attempted, unnamed, row_id, url in state.pending_index_files(
                watch,
                site_id,
                seed.url,
                seed.index_files_per_run,
            )
        ]
        for _, _, _, url, seed in sorted(pending, key=lambda row: row[:3]):
            if state.index_backlog_full(watch, site_id, site.max_items_per_run):
                break
            state.attempt_index_file(watch, site_id, url, self._clock())
            if not index_file_allowed(site, seed.url, url):
                run.refuse(url, "out_of_scope", "archive file is outside the index hosts")
                continue
            response, _ = await self._get(run, site, url, {})
            if response is None:
                continue
            if response.status in (404, 410):
                state.finish_index_file(watch, site_id, seed.url, url, "", (), self._clock())
                run.count(site, "index_files_absent")
                continue
            if response.status != 200 or response.truncated:
                detail = "index file exceeded the byte limit" if response.truncated else ""
                run.refuse(url, "index_unavailable", detail or f"HTTP {response.status}")
                continue
            try:
                leads: dict[str, str] = {}
                for link in index_rows(
                    response.body,
                    seed.index_delimiter,
                    seed.index_url_column,
                    max_bytes=min(run.spec.max_body_bytes, 64 << 20) * 8,
                ):
                    if (key := index_article_key(site, link)) is not None:
                        leads.setdefault(key, link)
            except ValueError as error:
                run.refuse(url, "index_unreadable", str(error))
                continue
            known = state.known_keys(watch, list(leads))
            state.finish_index_file(
                watch,
                site_id,
                seed.url,
                url,
                hashlib.sha256(response.body).hexdigest(),
                (link for key, link in leads.items() if key not in known),
                self._clock(),
            )
            run.count(site, "index_files_read")
        return state.pending_index_links(watch, site_id, site.max_items_per_run)

    async def _site(self, run: _Run, site: WatchSite) -> None:
        spec = run.spec
        scope = (spec.watch_id, site.site_id)
        has_index = any(seed.kind == "index" for seed in site.seeds)
        mixed_index = has_index and any(
            seed.kind in ("item", "list", "feed") for seed in site.seeds
        )
        index_first = mixed_index and self._state.index_first(spec.watch_id, site.site_id)
        checkpoints: list[Callable[[], None]] | None = [] if mixed_index else None
        candidates = await self._candidates(run, site, checkpoints, index_first=index_first)
        if checkpoints is not None:
            for write in checkpoints:
                write()
            candidates = self._state.pending_watch_leads(*scope, site.max_items_per_run)
        # Native rollback can return pending feed or forum leads to the incumbent.
        handed_back = (
            self._state.pending_watch_leads(*scope, max(500, site.max_items_per_run))
            if not mixed_index and _resumable_discovery(spec, site)
            else []
        )
        queued_urls = {row[0] for row in handed_back}
        if queued_urls:
            candidates = handed_back + [row for row in candidates if row[0] not in queued_urls]
        ordinary = {row[0]: row for row in (candidates if mixed_index else handed_back)}
        indexed: dict[str, IndexLead] = {}
        if has_index:
            archive_links = await self._read_indexes(run, site)
            indexed = {lead.url: lead for lead in archive_links}
            merged: dict[str, tuple[str, str, str]] = {}
            archived = (ordinary.get(url, (url, "", "")) for url in indexed)
            lanes = (archived, candidates) if index_first else (candidates, archived)
            for group in zip_longest(*lanes):
                for row in group:
                    if row is not None:
                        merged.setdefault(row[0], row)
            candidates = list(merged.values())
        # Items due a re-read come from memory, so an unchanged list page still revisits them.
        listed = {url for url, _, _ in candidates}
        candidates += [
            (url, "", "")
            for url in self._state.due_revisits(
                spec.watch_id, site.site_id, site.revisit_after_seconds, self._clock()
            )
            if url not in listed
        ]
        run.candidates += len(candidates)
        fetched = 0
        now = self._clock()
        # An item seed is one page watched for change: asked again every run, conditionally.
        watched = {seed.url for seed in site.seeds if seed.kind == "item"}

        def finish_lead(url: str) -> None:
            if url in indexed:
                self._state.finish_index_link(*scope, url)
            if url in ordinary:
                self._state.finish_watch_lead(*scope, url)

        for url, link_text, date_text in candidates:
            queued = indexed.get(url)
            if queued and index_article_key(site, url) is None:
                run.refuse(url, "out_of_scope", "archive lead is outside the article scope")
                continue
            if fetched >= site.max_items_per_run and not mixed_index:
                run.count(site, "deferred")
                continue
            key = item_key(site, url)
            known = self._state.item(spec.watch_id, key)
            refresh_date = (
                known is not None
                and url in queued_urls
                and parse_date(date_text, site.extraction.timezone) is not None
            )
            revisit = False
            if known is not None and url not in watched:
                due = (
                    known.revisits < len(site.revisit_after_seconds)
                    and now - known.first_seen >= site.revisit_after_seconds[known.revisits]
                )
                if not due and not refresh_date:
                    finish_lead(url)
                    run.skipped_known += 1
                    continue
                revisit = due
            if fetched >= site.max_items_per_run:
                run.count(site, "deferred")
                continue
            headers: dict[str, str] = {}
            if known is not None and not refresh_date:
                if known.etag:
                    headers["If-None-Match"] = known.etag
                if known.last_modified:
                    headers["If-Modified-Since"] = known.last_modified
            fetched += 1
            if queued:
                self._state.attempt_index_link(*scope, url, self._clock())
            if url in ordinary:
                self._state.attempt_watch_lead(*scope, url, self._clock())
            response, rules = await self._get(run, site, url, headers)
            if response is None:
                continue
            if response.status == 304 and known is not None and not refresh_date:
                self._state.touch_item(spec.watch_id, key, self._clock(), revisited=revisit)
                finish_lead(url)
                run.unchanged += 1
                continue
            if response.status != 200 or ((queued or url in queued_urls) and response.truncated):
                if response.status in (404, 410):
                    finish_lead(url)
                detail = "article exceeded the byte limit" if response.truncated else ""
                run.refuse(url, "item_unavailable", detail or f"HTTP {response.status}")
                continue
            try:
                extracted = extract_item(
                    response.body,
                    response.headers.get("content-type", ""),
                    response.final_url,
                    link_text=link_text,
                    date_hint=date_text,
                    extraction=site.extraction,
                )
            except (ValueError, TypeError) as error:
                run.refuse(url, "extraction_failed", str(error))
                continue
            self._emit(
                run,
                site,
                key,
                known,
                revisit,
                url,
                link_text,
                response,
                rules,
                extracted,
                index_lead=queued,
            )
            finish_lead(url)
        if mixed_index:
            self._state.set_index_first(*scope, not index_first)
        for seed in site.seeds:
            if seed.kind == "records":
                await self._records(run, site, seed)

    def _emit(
        self,
        run: _Run,
        site: WatchSite,
        key: str,
        known: SeenItem | None,
        revisit: bool,
        url: str,
        link_text: str,
        response: FetchedResponse,
        rules: _Robots | None,
        extracted: ExtractedItem,
        event: EventRecord | None = None,
        grounded: _Grounded | None = None,
        index_lead: IndexLead | None = None,
    ) -> bool:
        """Emit the document as a new or changed item (True), or record it as unchanged."""
        spec = run.spec
        published = extracted.published
        published_at = published.iso if published else ""
        digest = content_digest(extracted.title, published_at, extracted.body)
        etag = response.headers.get("etag", "")
        modified = response.headers.get("last-modified", "")
        if known is not None and known.content_sha256 == digest:
            self._state.save_item(
                spec.watch_id,
                key,
                known.item_id,
                url,
                etag,
                modified,
                digest,
                known.version,
                self._clock(),
                changed=False,
                revisited=revisit,
            )
            run.unchanged += 1
            return False
        version = known.version + 1 if known is not None else 1
        identity = known.item_id if known is not None else item_identity(spec, key)
        robots: Literal["allowed", "overridden"]
        if site.robots.mode == "override":
            robots, robots_reason = "overridden", site.robots.reason
        elif self._decision is not None and rules is not None and not rules.allowed(response.url):
            robots, robots_reason = "overridden", self._decision.ledger_reason()
        else:
            robots, robots_reason = "allowed", ""
        item = WatchItem(
            item_id=identity,
            version=version,
            change="changed" if known else "new",
            watch_id=spec.watch_id,
            spec_sha256=spec.digest(),
            site_id=site.site_id,
            record_source=spec.record_source,
            item_kind=site.item_kind,
            url=url,
            final_url=response.final_url,
            title=extracted.title,
            link_text=link_text,
            published_at=published_at,
            published_raw=published.raw if published else "",
            published_precision=published.precision if published else "none",
            author=extracted.author,
            body=extracted.body,
            language=extracted.language,
            language_source=extracted.language_source,
            links=extracted.links,
            content_type=response.content_type,
            content_sha256=digest,
            body_sha256=hashlib.sha256(response.body).hexdigest(),
            extraction=extracted.method,
            fetched_at=utc_iso(self._clock()),
            http_status=response.status,
            etag=etag,
            last_modified=modified,
            egress=self._egress,
            robots=robots,
            robots_reason=robots_reason,
            content_signal=rules.content_signal if rules else "",
            event_start=event.event_start.iso if event and event.event_start else None,
            event_end=event.event_end.iso if event and event.event_end else None,
            organiser=(event.organiser or None) if event else None,
            grounded_from=grounded.blocked_site if grounded else None,
            grounding_query=grounded.query if grounded else None,
            citation_url=grounded.citation_url if grounded else None,
            grounding_provider=grounded.provider if grounded else None,
            index_discovery=IndexDiscovery(
                pointer_url=index_lead.pointer_url,
                file_url=index_lead.file_url,
                file_sha256=index_lead.file_sha256,
                discovered_at=utc_iso(index_lead.discovered_at),
            )
            if index_lead
            else None,
        )
        staged = (
            self._state.stage_archive_item(spec.watch_id, run.run_id, item.line())
            if run.archive_delivery
            else nullcontext()
        )
        with staged:
            self._state.save_item(
                spec.watch_id,
                key,
                identity,
                url,
                etag,
                modified,
                digest,
                version,
                self._clock(),
                changed=True,
                revisited=revisit,
            )
        run.items.append(item)
        run.count(site, "new" if version == 1 else "changed")
        return True

    async def _fallback(self, run: _Run, site: WatchSite, trigger: str) -> GroundingReport:
        """The blocked site's grounding: ask about it, then read the top cited hosts' pages."""
        fallback = site.grounding
        if fallback is None:  # only called for a site that declares one
            raise ValueError(f"{site.site_id} has no grounding fallback")
        report = GroundingReport(site_id=site.site_id, query=fallback.query, trigger=trigger)
        if self._grounding is None:
            run.refuse(
                site.seeds[0].url, "grounding_unavailable", "no grounded search on this node"
            )
            return report.model_copy(update={"refused": "grounding_unavailable"})
        request = SearchRequest(
            query=SearchQuery(text=fallback.query, question_ids=("watch",)),
            limit=fallback.results,
            max_bytes=GROUNDING_MAX_BYTES,
            timeout_seconds=self._grounding_timeout,
        )
        try:
            answer = await self._grounding.request(request)
        except GhimeraRefused as refused:
            run.refuse(site.seeds[0].url, "grounding_failed", f"{refused.code}: {refused.detail}")
            return report.model_copy(update={"refused": str(refused.code)})
        seeds = {urlsplit(seed.url).hostname for seed in site.seeds}
        hosts: list[str] = []
        pages: list[tuple[str, str]] = []
        for hit in answer.hits:
            host = (urlsplit(hit.url).hostname or "").lower()
            if not host or site.allows(host) or host in seeds:
                continue  # the blocked site itself is not read another way
            if host not in hosts:
                if len(hosts) >= fallback.max_hosts:
                    continue
                hosts.append(host)
            if len(pages) < fallback.max_pages:
                pages.append((hit.url, hit.title))
        grounded_site = site.model_copy(
            update={
                "site_id": f"{site.site_id}.grounded",
                "hosts": tuple(hosts),
                "robots": RobotsPolicy(),
                "cookies": {},
                "extraction": Extraction(timezone=site.extraction.timezone),
                "grounding": None,
            }
        )
        provider = "/".join(self._grounding.identity)
        read = 0
        for url, title in pages:
            key = f"{site.site_id}:grounded:{canonical_url(url)}"
            known = self._state.item(run.spec.watch_id, key)
            headers: dict[str, str] = {}
            if known is not None:
                if known.etag:
                    headers["If-None-Match"] = known.etag
                if known.last_modified:
                    headers["If-Modified-Since"] = known.last_modified
            response, rules = await self._get(run, grounded_site, url, headers)
            if response is None:
                continue
            read += 1
            if response.status == 304 and known is not None:
                self._state.touch_item(run.spec.watch_id, key, self._clock(), revisited=False)
                run.unchanged += 1
                continue
            if response.status != 200:
                run.refuse(url, "item_unavailable", f"HTTP {response.status}")
                continue
            try:
                extracted = extract_item(
                    response.body,
                    response.headers.get("content-type", ""),
                    response.final_url,
                    link_text=title,
                    date_hint="",
                    extraction=grounded_site.extraction,
                )
            except (ValueError, TypeError) as error:
                run.refuse(url, "extraction_failed", str(error))
                continue
            origin = _Grounded(site.site_id, fallback.query, url, provider)
            self._emit(
                run,
                grounded_site,
                key,
                known,
                False,
                url,
                title,
                response,
                rules,
                extracted,
                grounded=origin,
            )
        return report.model_copy(
            update={"leads": len(answer.hits), "hosts": tuple(hosts), "pages": read}
        )

    async def _records(self, run: _Run, site: WatchSite, seed: WatchSeed) -> None:
        """One official JSON document; each of its records is an item, with no further request."""
        mapping = seed.records
        if mapping is None:  # the seed's validator makes this unreachable
            return
        held = self._state.page(seed.url)
        headers: dict[str, str] = {}
        if held:
            if held.etag:
                headers["If-None-Match"] = held.etag
            if held.last_modified:
                headers["If-Modified-Since"] = held.last_modified
        response, rules = await self._get(run, site, seed.url, headers)
        if response is None:
            return
        run.list_pages += 1
        run.count(site, "list_pages")
        if response.status == 304:
            run.count(site, "list_not_modified")
            return
        if response.status != 200:
            run.refuse(seed.url, "list_unavailable", f"HTTP {response.status}")
            return
        body_sha = hashlib.sha256(response.body).hexdigest()
        if held and held.body_sha256 == body_sha:
            run.count(site, "list_unchanged")
            return
        try:
            rows = records_of(response.body, mapping.path, mapping.format or "json")
        except ValueError as error:
            run.refuse(seed.url, "list_unreadable", str(error))
            return
        zone = mapping.date_zone or site.extraction.timezone
        emitted = deferred = 0
        for index, row in enumerate(rows):
            if mapping.require and missing(row, mapping.require):
                run.count(site, "records_skipped")
                continue
            try:
                record = read_record(row, mapping, zone, seed.url)
            except ValueError as error:
                run.refuse(f"{seed.url}#{index}", "record_unreadable", str(error))
                continue
            run.candidates += 1
            if emitted >= site.max_items_per_run:
                run.count(site, "deferred")
                deferred += 1
                continue
            language, source = language_of(site.extraction.language, record.body)
            extracted = ExtractedItem(
                title=record.title,
                published=record.published,
                author=record.organiser,
                body=record.body,
                language=language,
                language_source=source,
                links=(),
                method="records",
            )
            key = f"{site.site_id}:{record.key}"
            known = self._state.item(run.spec.watch_id, key)
            if self._emit(
                run, site, key, known, False, record.url, "", response, rules, extracted, record
            ):
                emitted += 1
        if deferred:
            return  # not saved: the next run reads the document again and takes the rest
        self._state.save_page(
            seed.url,
            response.headers.get("etag", ""),
            response.headers.get("last-modified", ""),
            body_sha,
            self._clock(),
        )


async def run_watches(
    runner: WatchRunner, specs: Sequence[WatchSpec], run_id: str
) -> list[tuple[WatchRunReceipt, list[WatchItem]]]:
    """Several watches at once: different hosts in parallel, each host one at a time."""
    return list(await asyncio.gather(*(runner.run(spec, run_id) for spec in specs)))
