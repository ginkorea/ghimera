"""Typed contracts for standing, scheduled, targeted collection (``ghimera.watch/1``).

A watch is a recipe for coming back to the same sources on a schedule and
collecting only what is new or changed: seeds (list pages, feeds, sitemaps,
index files or single items), link patterns to follow and to stop at, per-site
extraction (title, date, body, author, the original language kept), the pace
at which one host may be asked, and a cron-like cadence. A run emits
incremental :class:`WatchItem` records with stable ids and a
:class:`WatchRunReceipt` saying what was asked, what was new, what was
unchanged and what refused, by host.

Nothing here contacts a network or reads a model. The runner is
:mod:`ghimera.watch`; the scheduler is :mod:`ghimera.watch_command`.
"""

import hashlib
import json
import re
import tomllib
from pathlib import Path
from typing import Literal
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError

from pydantic import BaseModel, ConfigDict, Field, field_validator, model_validator

from ghimera.identifiers import RUN_ID_PATTERN

WATCH_SCHEMA = "ghimera.watch/1"
ITEM_SCHEMA = "ghimera.watch-item/1"
RECEIPT_SCHEMA = "ghimera.watch-run/1"

_ID = re.compile(RUN_ID_PATTERN)
_RECORD_SOURCE = re.compile(r"[a-z][a-z0-9_]{0,40}")
_HOST = re.compile(
    r"[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)+"
)


class _Frozen(BaseModel):
    model_config = ConfigDict(frozen=True, extra="forbid")


def _patterns(values: tuple[str, ...], field: str) -> tuple[str, ...]:
    for value in values:
        try:
            re.compile(value)
        except re.error as error:
            raise ValueError(f"{field} pattern {value!r} does not compile: {error}") from None
    return values


def _selectors(values: tuple[str, ...], field: str) -> tuple[str, ...]:
    """A selector is CSS, or XPath when written ``xpath:<expression>``; compiled at load."""
    from ghimera.watch_extract import compile_selector

    for value in values:
        try:
            compile_selector(value)
        except ValueError as error:
            raise ValueError(f"{field} selector {value!r}: {error}") from None
    return values


class WatchPace(_Frozen):
    """A fast human pace: one request at a time per host, jittered, capped per hour.

    Fast overall comes from many hosts in parallel, never from hammering one.
    A throttle (429/503 by default) cools the host down for at least
    ``backoff_seconds`` (doubling per retry, capped) or the server's
    ``Retry-After`` when that is longer; it never shortens a declared wait.
    """

    min_delay_seconds: float = Field(default=4.0, ge=1.0)
    max_delay_seconds: float = Field(default=9.0, ge=1.0)
    hourly_cap: int = Field(default=240, ge=1)
    backoff_seconds: float = Field(default=60.0, gt=0)
    backoff_max_seconds: float = Field(default=1800.0, gt=0)
    throttle_statuses: tuple[int, ...] = (429, 503)
    respect_retry_after: bool = True
    max_retries: int = Field(default=2, ge=0, le=5)
    blocked_retry_seconds: float = Field(default=21600.0, ge=60.0)

    @model_validator(mode="after")
    def _ordered(self) -> "WatchPace":
        if self.max_delay_seconds < self.min_delay_seconds:
            raise ValueError("max_delay_seconds is below min_delay_seconds")
        if self.backoff_max_seconds < self.backoff_seconds:
            raise ValueError("backoff_max_seconds is below backoff_seconds")
        return self


class RobotsPolicy(_Frozen):
    """Robots are honored unless an exact, reasoned, attributed override is recorded.

    An override is a decision about robots only. It never permits passing a
    login, paywall, CAPTCHA or any other explicit block, which is recorded as
    blocked and left alone.
    """

    mode: Literal["honor", "override"] = "honor"
    reason: str = ""
    decided_by: str = ""

    @model_validator(mode="after")
    def _reasoned(self) -> "RobotsPolicy":
        if self.mode == "override" and not (self.reason.strip() and self.decided_by.strip()):
            raise ValueError("a robots override names its reason and who decided it")
        return self


class WatchRobotsDecision(_Frozen):
    """A deployment's recorded owner decision to read past robots rules on its standing watches.

    The watch-mode counterpart of the mission collector's ``[http.robots]
    recorded_override`` (``ghimera.config.RobotsDecision``). Its scope is the hosts of
    every site of every standing spec the node serves, each spec itself pinned by
    digest, and the hosts a site's grounding fallback reaches; never an on-demand
    request. Each fetch it lets past a robots rule is counted on the run receipt by
    host, and each item it admits says ``robots = "overridden"`` with
    :meth:`ledger_reason`. It is a decision about robots only: a challenge, login,
    paywall or 401/403/451 is still a block, and the pace is unchanged.
    """

    schema_name: Literal["ghimera.watch-robots/1"] = Field(alias="schema")
    mode: Literal["recorded_override"]
    decision_id: str = Field(min_length=1)
    decided_by: str = Field(min_length=1)
    reason: str = Field(min_length=1)
    rulings: tuple[str, ...] = Field(min_length=1)

    model_config = ConfigDict(frozen=True, extra="forbid", populate_by_name=True)

    @model_validator(mode="after")
    def _recorded(self) -> "WatchRobotsDecision":
        if not all(v.strip() for v in (self.decision_id, self.decided_by, self.reason)) or not all(
            ruling.strip() for ruling in self.rulings
        ):
            raise ValueError("a robots decision names its id, who decided, why and the rulings")
        return self

    def ledger_reason(self) -> str:
        """The mission collector's ledger form: ``robots_override:<id>:<by>:<reason>``."""
        return f"robots_override:{self.decision_id}:{self.decided_by}:{self.reason}"

    @classmethod
    def from_toml(cls, path: Path) -> "WatchRobotsDecision":
        return cls.model_validate(tomllib.loads(path.read_text(encoding="utf-8")))


class Extraction(_Frozen):
    """Where a site's title, date, body and author are, and the language it is written in.

    Selectors are tried in order and the first that yields text wins; when none
    does, the generic reading (page metadata, ``article``/``main``/``body``)
    is used and the item says so (``extraction = "generic"``).
    """

    title: tuple[str, ...] = ()
    published: tuple[str, ...] = ()
    body: tuple[str, ...] = ()
    author: tuple[str, ...] = ()
    drop: tuple[str, ...] = ()
    title_strip: tuple[str, ...] = ()
    published_pattern: str = ""
    author_pattern: str = ""
    body_redact: tuple[str, ...] = ()
    redact_with: str = "[redacted]"
    timezone: str = "UTC"
    language: str = ""
    min_body_chars: int = Field(default=0, ge=0)

    @field_validator("title", "published", "body", "author", "drop")
    @classmethod
    def _compiled(cls, value: tuple[str, ...]) -> tuple[str, ...]:
        return _selectors(value, "extraction")

    @field_validator("title_strip", "body_redact")
    @classmethod
    def _strip(cls, value: tuple[str, ...]) -> tuple[str, ...]:
        return _patterns(value, "extraction pattern")

    @field_validator("published_pattern", "author_pattern")
    @classmethod
    def _one_pattern(cls, value: str) -> str:
        if value:
            _patterns((value,), "pattern")
        return value

    @field_validator("timezone")
    @classmethod
    def _zone(cls, value: str) -> str:
        try:
            ZoneInfo(value)
        except (ZoneInfoNotFoundError, ValueError):
            raise ValueError(f"unknown time zone {value!r}") from None
        return value


_TEMPLATE_FIELD = re.compile(r"[^\W\d][\w]*")


def _template(value: str, field: str) -> str:
    """``{name}`` placeholders over a record's top-level fields; no conversion, no format spec."""
    import string

    try:
        parsed = list(string.Formatter().parse(value))
    except ValueError as error:
        raise ValueError(f"records {field} template {value!r}: {error}") from None
    for _literal, name, spec, conversion in parsed:
        if name is None:
            continue
        if not _TEMPLATE_FIELD.fullmatch(name) or spec or conversion:
            raise ValueError(
                f"records {field} template {value!r}: write plain {{field}} placeholders"
            )
    return value


class RecordsMapping(_Frozen):
    """How one official JSON document becomes one item per record (``kind = "records"``).

    ``path`` is the dotted path to the list of records (empty: the document is the
    list); a segment written ``name[]`` is a list whose members' lists are joined
    (``data.bulletinList[].articleList``). ``format = "csv"`` reads a CSV file whose
    rows are the records. ``id``, ``title``, ``body`` and ``url`` are templates over each record's
    top-level fields (``"{calendarId}"``); ``event_start``, ``event_end`` and
    ``published`` name the field holding that date (at least one of the start and the
    publication date is named; ISO, ``YYYYMMDD[HHMMSS]``, the
    ROC calendar or any form :func:`ghimera.watch_dates.parse_date` reads), read in
    ``date_zone`` or else the site's extraction zone. ``organiser`` is who holds
    the event, as the publisher states it. Each item's body opens with the event
    date line, so the date travels with the text.
    """

    path: str = ""
    id: str = Field(min_length=1)
    title: str = Field(min_length=1)
    body: str = ""
    url: str = ""
    event_start: str = ""
    event_end: str = ""
    published: str = ""
    organiser: str = ""
    date_zone: str = ""
    # A CSV document (an official calendar file) instead of JSON; ``path`` is then unused.
    format: Literal["json", "csv"] | None = None
    # Records whose named fields are empty are skipped and counted, not refused (a
    # working-day calendar's ordinary days carry no remark).
    require: tuple[str, ...] | None = None

    @field_validator("id", "title", "body", "url")
    @classmethod
    def _templates(cls, value: str) -> str:
        return _template(value, "record")

    @field_validator("path")
    @classmethod
    def _path(cls, value: str) -> str:
        if value and not all(
            _TEMPLATE_FIELD.fullmatch(part.removesuffix("[]")) for part in value.split(".")
        ):
            raise ValueError(f"records path {value!r} is not dotted field names")
        return value

    @model_validator(mode="after")
    def _dated(self) -> "RecordsMapping":
        if not (self.event_start or self.published):
            raise ValueError("a records mapping names event_start, published, or both")
        if self.format == "csv" and self.path:
            raise ValueError("a CSV document is the list; it has no records path")
        return self

    @field_validator("date_zone")
    @classmethod
    def _zone(cls, value: str) -> str:
        if value:
            try:
                ZoneInfo(value)
            except (ZoneInfoNotFoundError, ValueError):
                raise ValueError(f"unknown time zone {value!r}") from None
        return value


class WatchSeed(_Frozen):
    """Where a site's candidates come from.

    ``list`` reads the anchors of an HTML page; ``feed`` reads RSS, Atom or a
    sitemap; ``item`` is one page watched for change; ``index`` reads a pointer
    file (``lastupdate.txt``), fetches the files whose URLs match
    ``index_pointer_pattern`` (zip or plain), and takes column
    ``index_url_column`` of each delimited row as a candidate URL; ``records``
    reads one official JSON document and makes each of its records an item
    (:class:`RecordsMapping`), with no further request.
    """

    url: str
    kind: Literal["list", "feed", "item", "index", "records"] = "list"
    index_pointer_pattern: str = ""
    index_delimiter: str = "\t"
    index_url_column: int = Field(default=4, ge=0)
    # Index files named by a 14-digit UTC stamp (GDELT: YYYYMMDDHHMMSS.gkg.csv.zip) are also
    # read backwards from the newest named one, ``index_window_minutes`` apart, up to
    # ``index_backfill_windows`` windows back, at most ``index_files_per_run`` files a run.
    index_window_minutes: int = Field(default=0, ge=0, le=1440)
    index_backfill_windows: int = Field(default=0, ge=0, le=20000)
    index_files_per_run: int = Field(default=4, ge=1, le=200)
    # Only on a ``records`` seed. ``None`` elsewhere, and left out of the spec's canonical
    # form, so the digest of every spec without it is what 0.4.18 computed.
    records: RecordsMapping | None = None

    @field_validator("url")
    @classmethod
    def _http(cls, value: str) -> str:
        if not re.match(r"https?://[^/\s]+", value):
            raise ValueError(f"seed {value!r} is not an absolute http(s) URL")
        return value

    @model_validator(mode="after")
    def _index(self) -> "WatchSeed":
        if self.kind == "index":
            if not self.index_pointer_pattern:
                raise ValueError("an index seed names index_pointer_pattern")
            _patterns((self.index_pointer_pattern,), "index_pointer_pattern")
        if (self.kind == "records") != (self.records is not None):
            raise ValueError("a records seed, and only a records seed, names its records mapping")
        return self


class GroundingFallback(_Frozen):
    """When the site is blocked, ask the web grounding about it and read what it cites.

    The site's intent in words (``query``, e.g. ``"49th ASEAN Summit 2026 dates venue"``)
    goes to the deployment's grounded search, the binding the mission collector uses
    (``ghimera.mcp-leads/1``, the platform's ``web.search``: Google Search grounding).
    The top cited hosts other than the site's own (at most ``max_hosts``) are read, at
    most ``max_pages`` pages, at the same pace and under the same robots decision,
    blocks and change detection as the site. Every item says where it came from
    (``grounded_from``, ``grounding_query``, ``citation_url``). ``results`` is the
    number of leads asked for: the mission collector's ``results_per_query`` (8).
    """

    query: str = Field(min_length=3, max_length=300)
    max_hosts: int = Field(default=3, ge=1, le=10)
    max_pages: int = Field(default=6, ge=1, le=30)
    results: int = Field(default=8, ge=1, le=20)


class WatchSite(_Frozen):
    """One site of a watch: its hosts, seeds, link rules, extraction and access facts."""

    site_id: str
    hosts: tuple[str, ...]
    seeds: tuple[WatchSeed, ...] = Field(min_length=1)
    follow: tuple[str, ...] = ()
    stop: tuple[str, ...] = ()
    paginate: tuple[str, ...] = ()
    paginate_order: Literal["ascending", "descending"] = "ascending"
    terms: tuple[str, ...] = ()
    max_pages_per_run: int = Field(default=3, ge=1, le=200)
    backfill_pages_per_run: int = Field(default=0, ge=0, le=200)
    max_items_per_run: int = Field(default=60, ge=1, le=5000)
    revisit_after_seconds: tuple[int, ...] = ()
    item_id_pattern: str = ""
    cookies: dict[str, str] = Field(default_factory=dict)
    cookie_reason: str = ""
    robots: RobotsPolicy = RobotsPolicy()
    extraction: Extraction = Extraction()
    item_kind: str = "article"
    # 0.4.19; None (unused) is left out of the canonical form, as for every later field.
    grounding: GroundingFallback | None = None

    @field_validator("follow", "stop", "paginate")
    @classmethod
    def _link_patterns(cls, value: tuple[str, ...]) -> tuple[str, ...]:
        return _patterns(value, "link")

    @field_validator("site_id")
    @classmethod
    def _site_id(cls, value: str) -> str:
        if not _ID.fullmatch(value):
            raise ValueError(f"site_id {value!r} is not one path segment")
        return value

    @field_validator("hosts")
    @classmethod
    def _hosts(cls, value: tuple[str, ...]) -> tuple[str, ...]:
        for host in value:
            if not _HOST.fullmatch(host.removeprefix(".")):
                raise ValueError(f"host {host!r} is not a lower-case host name (or .domain)")
        return value

    @field_validator("revisit_after_seconds")
    @classmethod
    def _revisits(cls, value: tuple[int, ...]) -> tuple[int, ...]:
        if any(b <= a for a, b in zip(value, value[1:], strict=False)) or any(
            v <= 0 for v in value
        ):
            raise ValueError("revisit_after_seconds must be positive and increasing")
        return value

    @model_validator(mode="after")
    def _consistent(self) -> "WatchSite":
        if self.item_id_pattern:
            compiled = re.compile(self.item_id_pattern)
            if "id" not in compiled.groupindex:
                raise ValueError("item_id_pattern has a named group 'id'")
        if self.cookies and not self.cookie_reason.strip():
            raise ValueError("a site that sends cookies says why (cookie_reason)")
        needs_follow = any(seed.kind not in ("item", "records") for seed in self.seeds)
        if needs_follow and not self.follow:
            raise ValueError("a site with list, feed or index seeds names follow patterns")
        return self

    def allows(self, host: str) -> bool:
        """An exact host, or any host under a ``.domain`` entry (and the domain itself)."""
        for allowed in self.hosts:
            if allowed.startswith("."):
                if host == allowed[1:] or host.endswith(allowed):
                    return True
            elif host == allowed:
                return True
        return False


class WatchSpec(_Frozen):
    """One standing watch. Its digest (:meth:`digest`) is its identity for approval."""

    schema_name: Literal["ghimera.watch/1"] = Field(alias="schema")
    watch_id: str
    title: str
    record_source: str
    schedule: str
    schedule_timezone: str = "UTC"
    sites: tuple[WatchSite, ...] = Field(min_length=1)
    pace: WatchPace = WatchPace()
    impersonation_profile: str = "chrome145"
    accept_language: str = ""
    timeout_seconds: float = Field(default=40.0, gt=0, le=600)
    max_body_bytes: int = Field(default=16 * 1024 * 1024, ge=1024)
    max_redirects: int = Field(default=5, ge=0, le=20)

    model_config = ConfigDict(frozen=True, extra="forbid", populate_by_name=True)

    @field_validator("watch_id")
    @classmethod
    def _watch_id(cls, value: str) -> str:
        if not _ID.fullmatch(value):
            raise ValueError(f"watch_id {value!r} is not one path segment")
        return value

    @field_validator("record_source")
    @classmethod
    def _record_source(cls, value: str) -> str:
        if not _RECORD_SOURCE.fullmatch(value):
            raise ValueError(f"record_source {value!r} is not [a-z][a-z0-9_]{{0,40}}")
        return value

    @field_validator("schedule")
    @classmethod
    def _cron(cls, value: str) -> str:
        from ghimera.watch_schedule import CronSchedule

        CronSchedule.parse(value)
        return value

    @field_validator("schedule_timezone")
    @classmethod
    def _schedule_zone(cls, value: str) -> str:
        try:
            ZoneInfo(value)
        except (ZoneInfoNotFoundError, ValueError):
            raise ValueError(f"unknown time zone {value!r}") from None
        return value

    @model_validator(mode="after")
    def _unique_sites(self) -> "WatchSpec":
        names = [site.site_id for site in self.sites]
        if len(names) != len(set(names)):
            raise ValueError("site_id values repeat")
        return self

    def canonical(self) -> bytes:
        # Optional fields added after 0.4.18 default to None and are left out, so a spec
        # that does not use them keeps the digest it was approved under.
        payload = self.model_dump(mode="json", by_alias=True, exclude_none=True)
        return json.dumps(
            payload, sort_keys=True, ensure_ascii=False, separators=(",", ":")
        ).encode()

    def digest(self) -> str:
        return hashlib.sha256(self.canonical()).hexdigest()

    @classmethod
    def from_toml(cls, path: Path, *, max_bytes: int = 1_000_000) -> "WatchSpec":
        size = path.stat().st_size
        if size > max_bytes:
            raise ValueError(f"watch spec {path} is {size} bytes, over {max_bytes}")
        return cls.model_validate(tomllib.loads(path.read_text(encoding="utf-8")))


class IndexDiscovery(_Frozen):
    pointer_url: str
    file_url: str
    file_sha256: str
    discovered_at: str


class WatchItem(_Frozen):
    """One new or changed document. ``item_id`` is stable; ``version`` counts changes."""

    schema_name: Literal["ghimera.watch-item/1"] = Field(
        default="ghimera.watch-item/1", alias="schema"
    )
    item_id: str
    version: int = Field(ge=1)
    change: Literal["new", "changed"]
    watch_id: str
    spec_sha256: str
    site_id: str
    record_source: str
    item_kind: str
    url: str
    final_url: str
    title: str
    link_text: str = ""
    published_at: str = ""
    published_raw: str = ""
    published_precision: Literal["second", "minute", "day", "none"] = "none"
    author: str = ""
    body: str = ""
    language: str = "und"
    language_source: Literal["declared", "detected", "undetermined"] = "undetermined"
    links: tuple[str, ...] = ()
    content_type: str = ""
    content_sha256: str
    body_sha256: str
    extraction: Literal["selectors", "generic", "pdf", "link_only", "records"]
    fetched_at: str
    http_status: int
    etag: str = ""
    last_modified: str = ""
    egress: str = ""
    robots: Literal["allowed", "overridden"]
    robots_reason: str = ""
    content_signal: str = ""
    # A ``records`` item: when the event starts and ends (ISO 8601) and who holds it.
    # ``None`` on every other item and left out of its line, as before 0.4.19.
    event_start: str | None = None
    event_end: str | None = None
    organiser: str | None = None
    # A page read because its site was blocked: the blocked site, the grounding query
    # asked, the page the grounding cited, and the grounded search that answered.
    grounded_from: str | None = None
    grounding_query: str | None = None
    citation_url: str | None = None
    grounding_provider: str | None = None
    index_discovery: IndexDiscovery | None = None

    model_config = ConfigDict(frozen=True, extra="forbid", populate_by_name=True)

    def line(self) -> str:
        return json.dumps(
            self.model_dump(mode="json", by_alias=True, exclude_none=True),
            ensure_ascii=False,
            sort_keys=True,
            separators=(",", ":"),
        )


class HostReport(_Frozen):
    host: str
    requests: int = 0
    not_modified: int = 0
    throttled: int = 0
    errors: int = 0
    blocked: str = ""
    capped: bool = False
    last_status: int = 0


class WatchRefusal(_Frozen):
    url: str
    host: str
    reason: str
    detail: str = ""


class GroundingReport(_Frozen):
    """One blocked site's grounding fallback in a run: what was asked and what it reached."""

    site_id: str
    query: str
    trigger: str
    leads: int = 0
    hosts: tuple[str, ...] = ()
    pages: int = 0
    refused: str = ""


class WatchRunReceipt(_Frozen):
    schema_name: Literal["ghimera.watch-run/1"] = Field(
        default="ghimera.watch-run/1", alias="schema"
    )
    run_id: str
    watch_id: str
    spec_sha256: str
    record_source: str
    egress: str
    started_at: str
    finished_at: str
    list_pages: int
    candidates: int
    skipped_known: int
    items_new: int
    items_changed: int
    items_unchanged: int
    newest_published_at: str = ""
    sites: dict[str, dict[str, int]] = Field(default_factory=dict)
    hosts: tuple[HostReport, ...] = ()
    refusals: tuple[WatchRefusal, ...] = ()
    items_file: str = ""
    # Under a deployment's robots decision (0.4.19): its id, and per host the fetches it
    # let past a robots rule. ``None`` without one, and left out of the line.
    robots_decision: str | None = None
    robots_overridden: dict[str, int] | None = None
    grounded: tuple[GroundingReport, ...] | None = None

    model_config = ConfigDict(frozen=True, extra="forbid", populate_by_name=True)

    def line(self) -> str:
        return json.dumps(
            self.model_dump(mode="json", by_alias=True, exclude_none=True),
            ensure_ascii=False,
            sort_keys=True,
            separators=(",", ":"),
        )
