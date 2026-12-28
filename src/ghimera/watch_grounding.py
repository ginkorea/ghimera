"""The grounded search a blocked watch site falls back on (0.4.19, 0.4.20).

A watch site that declares a :class:`~ghimera.watch_types.GroundingFallback` and is
blocked in a run asks the deployment's grounded search about it. Two bindings:

* ``ghimera.gemini-grounding/1`` (0.4.20): Gemini with Google Search
  grounding, called directly with the key in ``GEMINI_API_KEY``, else
  ``GOOGLE_API_KEY``. :class:`GeminiGroundedSearch`
  turns each grounding chunk into a lead, reading Google's redirect link's ``Location``
  without following it;
* ``ghimera.mcp-leads/1`` (0.4.19): the mission collector's ``[search]`` binding, a
  search tool behind a REST route, called by :class:`RestLeadClient` with a bearer.

A key or bearer is read from the environment only; it is never logged, printed,
written or put in a refusal.
"""

import ipaddress
import json
import tomllib
from collections.abc import Mapping
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

from pydantic import BaseModel, ConfigDict, Field, JsonValue

from ghimera.mcp_lead_config import McpLeadConfig
from ghimera.mcp_leads import McpLeadSearch
from ghimera.refusals import FetchFailure, RefusalCode
from ghimera.research_types import SearchHit, SearchRequest, SearchResponse
from ghimera.search import GroundedSearch

#: The bound on one grounding answer: the mission collector's ``max_input_bytes`` (8 MiB).
GROUNDING_MAX_BYTES = 8 * 1024 * 1024
#: The deadline of one grounded search: the mission collector's
#: ``request_timeout_seconds`` (live grounded searches took 16-19 s).
GROUNDING_TIMEOUT_SECONDS = 300.0


class RestLeadClient:
    """A tool's REST invocation route (``POST {"args": ...}``) as an MCP lead client.

    The route names the tool (``…/api/v1/tools/web.search/invocations``); a call for any
    other tool is refused. The answer envelope is handed to the lead reader as the
    tool's structured content.
    """

    def __init__(self, endpoint: str, bearer: str, *, session: Any = None) -> None:
        if not bearer.strip():
            raise ValueError("the grounding bearer is empty")
        self._endpoint, self._bearer = endpoint, bearer
        self._session = session

    @property
    def endpoint(self) -> str:
        return self._endpoint

    async def call_tool(
        self,
        name: str,
        arguments: dict[str, JsonValue],
        *,
        max_bytes: int,
        timeout_seconds: float,
    ) -> bytes:
        if f"/tools/{name}/invocations" not in urlsplit(self._endpoint).path:
            raise FetchFailure(RefusalCode.ADAPTER_CONTRACT, 0, f"the route does not serve {name}")
        session = self._session
        if session is None:
            from curl_cffi.requests import AsyncSession

            session = self._session = AsyncSession()
        try:
            response = await session.post(
                self._endpoint,
                json={"args": arguments},
                headers={"Authorization": f"Bearer {self._bearer}", "Accept": "application/json"},
                timeout=timeout_seconds,
            )
        except Exception:  # transport errors carry no credential; none is surfaced
            raise FetchFailure(
                RefusalCode.SEARCH_UNAVAILABLE, 0, "the grounding did not answer"
            ) from None
        body: bytes = response.content
        if response.status_code != 200:
            raise FetchFailure(
                RefusalCode.SEARCH_UNAVAILABLE,
                0,
                f"the grounding answered HTTP {response.status_code}",
            )
        if len(body) > max_bytes:
            raise FetchFailure(RefusalCode.ADAPTER_CONTRACT, max_bytes)
        try:
            envelope = json.loads(body)
        except json.JSONDecodeError:
            raise FetchFailure(
                RefusalCode.SEARCH_UNAVAILABLE, len(body), "the grounding answer is not JSON"
            ) from None
        return json.dumps({"isError": False, "structuredContent": envelope}).encode()

    async def close(self) -> None:
        if self._session is not None:
            await self._session.close()


class GeminiGroundingConfig(BaseModel):
    """``ghimera.gemini-grounding/1``: Gemini's grounding, called directly."""

    model_config = ConfigDict(extra="forbid", frozen=True, populate_by_name=True)
    schema_name: str = Field(alias="schema", pattern=r"^ghimera\.gemini-grounding/1$")
    #: The model asked when the binding names none.
    model: str = Field(default="gemini-3.6-flash", pattern=r"^[a-z0-9][a-z0-9.-]*$")
    endpoint: str = "https://generativelanguage.googleapis.com/v1beta"
    #: Where the key is read from, in order.
    key_env: tuple[str, ...] = ("GEMINI_API_KEY", "GOOGLE_API_KEY")
    #: The redirect resolver's deadline per link.
    resolve_timeout_seconds: float = Field(default=8.0, gt=0, le=60)


_REDIRECT_HOST = "vertexaisearch.cloud.google.com"


def _public_url(value: str) -> str:
    """``value`` when it is an http(s) URL to a public host name or address, else ``""``."""
    parts = urlsplit(value)
    host = (parts.hostname or "").lower()
    if parts.scheme not in ("http", "https") or not host or parts.username or parts.password:
        return ""
    try:
        address = ipaddress.ip_address(host)
    except ValueError:
        local = host in ("localhost",) or host.endswith((".local", ".internal", ".localhost"))
        return "" if local or "." not in host else value
    return value if address.is_global else ""


class GeminiGroundedSearch(GroundedSearch):
    """Gemini with Google Search grounding over REST: one question, its cited pages.

    A chunk's link on Google's redirect host is resolved by reading the ``Location`` of
    one ``HEAD`` request, never followed (the platform's ``grounding_redirects``); a link
    that does not resolve to a public page is left out. The key goes in the
    ``x-goog-api-key`` header and nowhere else.
    """

    name = "gemini-grounding"
    revision = "rest-v1beta/1"

    def __init__(self, config: GeminiGroundingConfig, api_key: str, *, session: Any = None) -> None:
        if not api_key.strip():
            raise ValueError("the grounding key is empty")
        self._config, self._key, self._session = config, api_key, session

    def _client(self) -> Any:
        if self._session is None:
            from curl_cffi.requests import AsyncSession

            self._session = AsyncSession()
        return self._session

    async def request(self, request: SearchRequest) -> SearchResponse:
        url = f"{self._config.endpoint.rstrip('/')}/models/{self._config.model}:generateContent"
        prompt = (
            f"{request.query.text}\n\nAnswer from official and authoritative sources "
            "(the organiser, the host government, state news agencies), with dates."
        )
        try:
            answer = await self._client().post(
                url,
                json={
                    "contents": [{"role": "user", "parts": [{"text": prompt}]}],
                    "tools": [{"google_search": {}}],
                },
                headers={"x-goog-api-key": self._key, "Content-Type": "application/json"},
                timeout=request.timeout_seconds,
            )
        except Exception:  # transport errors carry no key; none is surfaced
            raise FetchFailure(
                RefusalCode.SEARCH_UNAVAILABLE, 0, "the grounding provider did not answer"
            ) from None
        raw: bytes = answer.content
        if answer.status_code != 200:
            raise FetchFailure(
                RefusalCode.SEARCH_UNAVAILABLE,
                len(raw),
                f"the grounding provider answered HTTP {answer.status_code}",
            )
        if len(raw) > request.max_bytes:
            raise FetchFailure(RefusalCode.ADAPTER_CONTRACT, request.max_bytes)
        try:
            payload = json.loads(raw)
            candidates = payload.get("candidates") or []
            meta = (candidates[0].get("groundingMetadata") or {}) if candidates else {}
            chunks = meta.get("groundingChunks") or []
        except (json.JSONDecodeError, AttributeError, TypeError):
            raise FetchFailure(
                RefusalCode.SEARCH_UNAVAILABLE, len(raw), "the grounding answer is unreadable"
            ) from None
        if not meta.get("webSearchQueries") and not chunks:
            raise FetchFailure(
                RefusalCode.SEARCH_UNAVAILABLE, len(raw), "the provider did not search"
            )
        hits: list[SearchHit] = []
        seen: set[str] = set()
        for chunk in chunks:
            web = chunk.get("web") if isinstance(chunk, dict) else None
            if not isinstance(web, dict) or not isinstance(web.get("uri"), str):
                continue
            target = await self._resolve(web["uri"])
            if not target or target in seen:
                continue
            seen.add(target)
            hits.append(SearchHit(url=target, title=str(web.get("title") or ""), snippet=""))
            if len(hits) >= request.limit:
                break
        return SearchResponse(raw=raw, hits=tuple(hits))

    async def _resolve(self, link: str) -> str:
        if (urlsplit(link).hostname or "").lower() != _REDIRECT_HOST:
            return _public_url(link)
        try:
            answer = await self._client().head(
                link, allow_redirects=False, timeout=self._config.resolve_timeout_seconds
            )
        except Exception:
            return ""
        if answer.status_code not in (301, 302, 303, 307, 308):
            return ""
        return _public_url(str(answer.headers.get("location", "")))


def grounding_from(
    binding: Path, environ: Mapping[str, str], bearer_env: str = ""
) -> tuple[GroundedSearch | None, str]:
    """The grounded search a binding file names, or ``None``, and why (never the secret)."""
    raw = tomllib.loads(binding.read_text(encoding="utf-8"))
    if raw.get("schema") == "ghimera.gemini-grounding/1":
        config = GeminiGroundingConfig.model_validate(raw)
        for name in config.key_env:
            key = environ.get(name, "").strip()
            if key:
                return GeminiGroundedSearch(config, key), f"key from ${name}"
        return None, "no key in $" + " or $".join(config.key_env)
    bearer = environ.get(bearer_env, "").strip() if bearer_env else ""
    if "search" in raw:
        return _configured_search(binding, bearer)
    mcp = McpLeadConfig.model_validate(raw)
    if not bearer:
        return None, f"no bearer in ${bearer_env or '(unnamed)'}"
    return McpLeadSearch(mcp, RestLeadClient(mcp.endpoint, bearer)), f"bearer from ${bearer_env}"


def _configured_search(binding: Path, bearer: str) -> tuple[GroundedSearch, str]:
    """Resolve the search binding in a full Ghimera configuration."""
    from pydantic import SecretStr

    from ghimera.config import GhimeraConfig
    from ghimera.onion_index import OnionIndexSearch
    from ghimera.onion_index_config import OnionIndexConfig
    from ghimera.search_config import SearxConfig
    from ghimera.searxng import SearxHtmlSearch, SearxSearch

    config = GhimeraConfig.from_toml(binding)
    if isinstance(config.search, OnionIndexConfig):
        credential = SecretStr(bearer) if config.search.authorization != "none" else None
        return OnionIndexSearch(config.search, credential=credential), "onion index"
    if isinstance(config.search, SearxConfig):
        html = config.search.response_format == "html"
        return (SearxHtmlSearch if html else SearxSearch)(config, config.search), "SearXNG"
    raise ValueError("a search binding names SearXNG, an onion index, Gemini or an MCP lead tool")
