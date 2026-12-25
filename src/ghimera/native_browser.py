"""Render a native acquisition's HTML using the existing isolated browser."""

import asyncio
import base64
from collections.abc import Callable
from typing import Any

from ghimera.browser import IsolatedBrowserRenderer
from ghimera.models import Page, Scope
from ghimera.refusals import GhimeraRefused, RefusalCode

MAX_BYTES = 8 * 1024 * 1024
MAX_RESOURCES = 128


def _page(data: dict[str, Any], maximum: int) -> Page:
    encoded = data["body_b64"]
    if not isinstance(encoded, str) or len(encoded) > 4 * ((maximum + 2) // 3):
        raise GhimeraRefused(RefusalCode.BOUND_EXCEEDED)
    body = base64.b64decode(encoded, validate=True)
    if len(body) > maximum:
        raise GhimeraRefused(RefusalCode.BOUND_EXCEEDED)
    return Page(
        url=data["url"],
        final_url=data["final_url"],
        status=data["status"],
        content_type=data["content_type"],
        headers=data["headers"],
        body=body,
    )


async def render(
    renderer: IsolatedBrowserRenderer,
    request: dict[str, Any],
    resource: Callable[[str, int], dict[str, Any]],
) -> dict[str, Any]:
    class Resources:
        async def fetch(self, url: str) -> Page:
            answer = resource(url, maximum)
            if answer.get("ok") is not True:
                raise GhimeraRefused(RefusalCode.FETCH_FAILED)
            return _page(answer, maximum)

    maximum = min(MAX_BYTES, renderer.config.max_input_bytes)
    try:
        if renderer.config.max_resources > MAX_RESOURCES:
            raise GhimeraRefused(RefusalCode.BOUND_EXCEEDED)
        scope = Scope(allowed_hosts=request["hosts"], max_depth=0, content_types=("text/html",))
        page = _page(request, maximum)
        timeout = request["timeout_seconds"]
        async with asyncio.timeout(timeout):
            result = await renderer.render(page, scope, Resources(), timeout_seconds=timeout)
        if len(result.html) > MAX_BYTES:
            raise GhimeraRefused(RefusalCode.BOUND_EXCEEDED)
    except GhimeraRefused as error:
        return {"ok": False, "code": error.code.value}
    except TimeoutError:
        return {"ok": False, "code": "bound_exceeded"}
    return {
        "ok": True,
        "html": result.html.decode("utf-8"),
        "source_sha256": result.source_sha256,
        "html_sha256": result.html_sha256,
        "config_digest": result.config_digest,
        "browser_sha256": result.browser_sha256,
        "driver_revision": result.driver_revision,
        "resources": len(result.resources),
        "resources_refused": sum(item.refusal is not None for item in result.resources),
    }
