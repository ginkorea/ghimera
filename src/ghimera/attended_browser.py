"""Read one page through a browser that a person opened and keeps signed in as they like.

The native core starts this through ``ghimera.native_worker --attended-browser FILE``. FILE holds
the ``[human_browser]`` table of ``examples/human-browser.toml``: which tab, which
origins and paths it may open. Nothing here answers a login, a paywall or a human check: the page
is reported as ``barrier`` and the person can pass it themselves, in their own browser,
before the next visit.
"""

import hashlib
import tomllib
from pathlib import Path
from typing import Any

from ghimera.human_browser import ChromiumHumanSession, HumanBrowserSession
from ghimera.human_browser_types import BrowserCapture, HumanBrowserConfig
from ghimera.refusals import GhimeraRefused, RefusalCode

BARRIERS = {RefusalCode.LOGIN_WALL, RefusalCode.PAYWALL, RefusalCode.CHALLENGE_NOT_SOLVED}


def attended_from(path: Path) -> HumanBrowserSession:
    raw = tomllib.loads(path.read_text(encoding="utf-8"))
    if set(raw) != {"human_browser"}:
        raise ValueError("an attended browser file holds one [human_browser] table")
    config = HumanBrowserConfig.model_validate(raw["human_browser"])
    if config.assistance_reasons:
        raise ValueError("a standing watch waits for nobody: leave assistance_reasons empty")
    return ChromiumHumanSession(config, assistant=None)


async def attended_page(session: HumanBrowserSession, args: dict[str, Any]) -> dict[str, Any]:
    url, timeout = args.get("url"), args.get("timeout_seconds")
    if (
        not isinstance(url, str)
        or not isinstance(timeout, (int, float))
        or isinstance(timeout, bool)
        or timeout <= 0
    ):
        return {"ok": False, "code": "bad_request"}
    try:
        capture = await session.capture(url, timeout_seconds=float(timeout))
    except GhimeraRefused as error:
        if error.code in BARRIERS:
            return {"ok": True, "barrier": error.code.value}
        return {"ok": False, "code": error.code.value}
    if not isinstance(capture, BrowserCapture):
        return {"ok": False, "code": RefusalCode.CONTENT_TYPE_UNWANTED.value}
    evidence = capture.evidence
    return {
        "ok": True,
        "html": capture.dom.decode("utf-8"),
        "final_url": evidence.final_url,
        "evidence": {
            "acquisition": evidence.acquisition,
            "dom_sha256": hashlib.sha256(capture.dom).hexdigest(),
            "session_id": evidence.session_id,
            "policy_digest": evidence.policy_digest,
            "browser_version": evidence.browser_version,
            "driver_version": evidence.driver_version,
            "route": evidence.declared_route,
        },
    }
