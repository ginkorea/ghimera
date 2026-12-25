"""On-demand targeted runs (``ghimera.watch-request/1``): one bounded run of the watch machinery.

A caller that needs a missing source NOW names what to read and the bounds; the request is
turned into a one-time :class:`~ghimera.watch_types.WatchSpec` and run once by the same
runner, at the same human pace, with the same change detection, block recording and
output as a scheduled watch. It carries no robots override of its own; it reads past
robots rules only when the node serves requests under the deployment's recorded decision
(``ghimera-watch serve --requests-under-decision``, 0.4.20), recorded and counted exactly
as for a standing watch. It never sends cookies, and reads only the exact hosts its seeds name
(or the ``hosts`` it lists). Search terms do not search the web: they keep the list and
feed links whose text or URL contains one of them. The batch lands under the request's
``record_source`` like any watch batch, its ``watch_id`` ``req-<request_id>``.
"""

import json
import re
from pathlib import Path
from typing import Literal, NotRequired, TypedDict
from urllib.parse import urlsplit

from pydantic import BaseModel, ConfigDict, Field, field_validator

from ghimera.identifiers import RUN_ID_PATTERN
from ghimera.watch_types import WatchSpec

REQUEST_SCHEMA = "ghimera.watch-request/1"
_ID = re.compile(RUN_ID_PATTERN)


class _RequestSite(TypedDict):
    site_id: str
    hosts: list[str]
    seeds: list[dict[str, str]]
    follow: list[str]
    max_pages_per_run: int
    extraction: dict[str, str]
    max_items_per_run: NotRequired[int]
    terms: NotRequired[list[str]]


class RequestList(BaseModel):
    model_config = ConfigDict(frozen=True, extra="forbid")

    url: str
    kind: Literal["list", "feed"] = "list"
    follow: tuple[str, ...] = ()


class WatchRequest(BaseModel):
    model_config = ConfigDict(frozen=True, extra="forbid", populate_by_name=True)

    schema_name: Literal["ghimera.watch-request/1"] = Field(alias="schema")
    request_id: str
    record_source: str
    requested_by: str
    reason: str
    urls: tuple[str, ...] = ()
    lists: tuple[RequestList, ...] = ()
    terms: tuple[str, ...] = ()
    hosts: tuple[str, ...] = ()
    max_items: int = Field(default=100, ge=1, le=2000)
    max_pages_per_site: int = Field(default=3, ge=1, le=50)
    deadline_seconds: float = Field(default=3600.0, ge=60.0, le=6 * 3600.0)
    language: str = ""
    timezone: str = "UTC"
    accept_language: str = ""

    @field_validator("request_id")
    @classmethod
    def _request_id(cls, value: str) -> str:
        if not _ID.fullmatch(value) or len(value) > 80:
            raise ValueError(f"request_id {value!r} is not one short path segment")
        return value

    @field_validator("requested_by", "reason")
    @classmethod
    def _stated(cls, value: str) -> str:
        if not value.strip():
            raise ValueError("a request names who asked and why")
        return value

    def watch_id(self) -> str:
        return f"req-{self.request_id}"

    def to_spec(self) -> WatchSpec:
        """One site per host: item seeds for ``urls``, list or feed seeds for ``lists``."""
        if not self.urls and not self.lists:
            raise ValueError("a request names urls or lists to read")
        by_host: dict[str, _RequestSite] = {}
        seeds = [(url, "item", ()) for url in self.urls] + [
            (one.url, one.kind, one.follow) for one in self.lists
        ]
        for url, kind, follow in seeds:
            host = (urlsplit(url).hostname or "").lower()
            site = by_host.setdefault(
                host,
                {
                    "site_id": f"req.{host}",
                    "hosts": [host, *self.hosts],
                    "seeds": [],
                    "follow": [],
                    "max_pages_per_run": self.max_pages_per_site,
                    "extraction": {"timezone": self.timezone, "language": self.language},
                },
            )
            site["seeds"].append({"url": url, "kind": kind})
            if kind != "item":
                patterns = list(follow) or [rf"^https?://{re.escape(host)}/."]
                site["follow"].extend(patterns)
        share = max(1, self.max_items // max(1, len(by_host)))
        sites = []
        for site in by_host.values():
            site["max_items_per_run"] = share
            if self.terms:
                site["terms"] = list(self.terms)
            sites.append(site)
        return WatchSpec.model_validate(
            {
                "schema": "ghimera.watch/1",
                "watch_id": self.watch_id(),
                "title": f"on-demand: {self.reason[:120]}",
                "record_source": self.record_source,
                "schedule": "0 0 1 1 *",
                "sites": sites,
                "accept_language": self.accept_language,
            }
        )

    @classmethod
    def from_file(cls, path: Path, *, max_bytes: int = 200_000) -> "WatchRequest":
        if path.stat().st_size > max_bytes:
            raise ValueError(f"request {path} is over {max_bytes} bytes")
        return cls.model_validate(json.loads(path.read_text(encoding="utf-8")))
