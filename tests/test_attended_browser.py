"""The attended browser operation the native core calls. No browser is started."""

import asyncio
import hashlib
import os
from types import SimpleNamespace

import pytest

pytest.importorskip("curl_cffi")

from ghimera import attended_browser
from ghimera.human_browser_types import BrowserCapture
from ghimera.refusals import GhimeraRefused, RefusalCode

FRAGMENT = """[human_browser]
schema = "ghimera.human-browser/1"
adapter = "patchright_cdp"
adapter_revision = "ghimera-human-chromium/1"
driver_version = "1.63.0"
session_id = "reading-tab"
control_endpoint = "ws://127.0.0.1:9222/devtools/browser/abc"
target_id = "TAB1"
lifecycle = "caller_managed"
network_boundary = "operator_managed_browser"
declared_route = "direct"
assistance_reasons = {reasons}
max_assistance_attempts = {attempts}
timeout_seconds = 60.0
assistance_timeout_seconds = 60.0
cleanup_timeout_seconds = 5.0
max_dom_bytes = 2097152
[[human_browser.origins]]
origin = "https://publisher.example"
path_prefixes = ["/research"]
allow_http = false
"""


class Session:
    def __init__(self, answer):
        self.answer = answer

    async def capture(self, url, *, timeout_seconds):
        if isinstance(self.answer, Exception):
            raise self.answer
        return self.answer


def page(answer):
    return asyncio.run(
        attended_browser.attended_page(
            Session(answer), {"url": "https://publisher.example/research/1", "timeout_seconds": 5}
        )
    )


def test_a_page_comes_back_with_its_digest():
    dom = "<html>港</html>".encode()
    evidence = SimpleNamespace(
        final_url="https://publisher.example/research/1",
        acquisition="browser_dom",
        session_id="reading-tab",
        policy_digest="a" * 64,
        browser_version="Chrome/1",
        driver_version="1.63.0",
        declared_route="direct",
    )
    found = page(BrowserCapture.model_construct(dom=dom, evidence=evidence))
    assert found["ok"] and found["html"] == "<html>港</html>"
    assert found["evidence"]["dom_sha256"] == hashlib.sha256(dom).hexdigest()


@pytest.mark.parametrize("code", sorted(attended_browser.BARRIERS))
def test_a_login_or_human_check_is_reported_and_left_to_the_person(code):
    assert page(GhimeraRefused(code)) == {"ok": True, "barrier": code.value}


def test_other_refusals_are_failures():
    assert page(GhimeraRefused(RefusalCode.OUT_OF_SCOPE)) == {"ok": False, "code": "out_of_scope"}


def test_a_standing_watch_waits_for_nobody(tmp_path):
    file = tmp_path / "browser.toml"
    file.write_text(FRAGMENT.format(reasons='["login_wall"]', attempts=1))
    with pytest.raises(ValueError, match="waits for nobody"):
        attended_browser.attended_from(file)


@pytest.mark.skipif("CHIMERA_TEST_BROWSER" not in os.environ, reason="needs a real browser")
def test_a_real_tab_reports_the_check_then_the_page_once_the_person_passed_it(tmp_path):
    from tests.test_human_browser import interactive_source, with_browser

    with interactive_source() as origin:

        async def operation(selected, tab, unrelated):
            file = tmp_path / "attended.toml"
            file.write_text(
                FRAGMENT.format(reasons="[]", attempts=0)
                .replace("ws://127.0.0.1:9222/devtools/browser/abc", selected.control_endpoint)
                .replace("TAB1", selected.target_id)
                .replace("https://publisher.example", origin)
                .replace("allow_http = false", "allow_http = true")
            )
            session = attended_browser.attended_from(file)
            args = {"url": origin + "/research/article", "timeout_seconds": 20}
            assert await attended_browser.attended_page(session, args) == {
                "ok": True,
                "barrier": "challenge_not_solved",
            }
            await tab.locator("#human").click()  # the person, in their own tab
            await tab.locator("#evidence").wait_for()
            found = await attended_browser.attended_page(session, args)
            assert found["ok"] and "同一瀏覽器" in found["html"]
            assert found["evidence"]["acquisition"] == "browser_dom"
            args["url"] = origin + "/other"
            outside = await attended_browser.attended_page(session, args)
            assert not outside["ok"]

        asyncio.run(with_browser(tmp_path, origin, operation))
