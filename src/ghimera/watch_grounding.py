"""The grounded search a blocked watch site falls back on (0.4.19).

A watch site that declares a :class:`~ghimera.watch_types.GroundingFallback` and is
blocked in a run asks the deployment's grounded search about it: the same binding
the mission collector uses (``ghimera.mcp-leads/1``, read by
:class:`~ghimera.mcp_leads.McpLeadSearch`), which on TAIPAN is the Spine's
``web.search`` tool (Gemini with Google Search grounding). This module supplies the
node's side of that binding: :class:`SpineLeadClient` calls the tool's REST
invocation route with the bearer it is handed, and :func:`grounded_search` builds
the provider from the binding file. The bearer is never logged, printed or written.
"""

import json
import tomllib
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

from pydantic import JsonValue

from ghimera.mcp_lead_config import McpLeadConfig
from ghimera.mcp_leads import McpLeadSearch
from ghimera.refusals import FetchFailure, RefusalCode

#: The bound on one grounding answer: the mission collector's ``max_input_bytes`` (8 MiB).
GROUNDING_MAX_BYTES = 8 * 1024 * 1024
#: The deadline of one grounded search: the mission collector's
#: ``request_timeout_seconds`` (live grounded searches took 16-19 s; QA-GHIMERA-35).
GROUNDING_TIMEOUT_SECONDS = 300.0


class SpineLeadClient:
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


def grounded_search(binding: Path, bearer: str) -> tuple[McpLeadSearch, SpineLeadClient]:
    """The grounded search a ``ghimera.mcp-leads/1`` binding file names, with its client."""
    config = McpLeadConfig.model_validate(tomllib.loads(binding.read_text(encoding="utf-8")))
    client = SpineLeadClient(config.endpoint, bearer)
    return McpLeadSearch(config, client), client
