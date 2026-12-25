"""Writes fixtures/browser_records.json: browser settings and records as the Python version makes them.

usage: make_browser_records.py FILE   (needs the Python package; no browser is started and nothing is contacted)
"""

import base64
import hashlib
import io
import json
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "src"))

from ghimera.browser_config import BrowserConfig  # noqa: E402
from ghimera.browser_navigation_types import BrowserNavigationEvidence, BrowserNavigationHop  # noqa: E402
from ghimera.browser_pagination_types import BrowserPaginationEvidence  # noqa: E402
from ghimera.browser_tor import BrowserTorEvidence  # noqa: E402
from ghimera.browser_types import RenderResource, RenderResult  # noqa: E402
from ghimera.human_browser_types import (  # noqa: E402
    AssistanceObservation,
    BrowserAssistanceRequest,
    BrowserDownloadEvidence,
    BrowserResponseEvidence,
    HumanBrowserConfig,
    HumanBrowserEvidence,
    validate_browser_body,
)

SITE = "https://publisher.example"
A, B, LOGIN = SITE + "/research/a", SITE + "/research/b", SITE + "/login"
PROBE = "https://check.torproject.org/api/ip"
DOCX = "application/vnd.openxmlformats-officedocument.wordprocessingml.document"
DOM, LANDING, PDF = "<html><p>読</p></html>".encode(), b"<html>one</html>", b"%PDF-1.7 x"
NAVIGATION = dict(
    schema="ghimera.browser-navigation/1",
    adapter_revision="ghimera-chromium-navigation-guard/1",
    interception_owner="exclusive_main_frame_during_operation",
    max_redirects=2,
    admission_timeout_seconds=10,
    cleanup_timeout_seconds=3,
)
out = []


def sha(data):
    return hashlib.sha256(data).hexdigest()


def policy(**more):
    table = dict(
        schema="ghimera.human-browser/1",
        adapter="patchright_page",
        adapter_revision="ghimera-human-chromium/1",
        driver_version="1.63.0",
        session_id="desk",
        target_id="TAB1",
        lifecycle="caller_managed",
        network_boundary="operator_managed_browser",
        declared_route="direct",
        origins=[dict(origin=SITE, path_prefixes=["/research", "/login"], allow_http=False)],
        assistance_reasons=["login_wall"],
        max_assistance_attempts=2,
        timeout_seconds=180,
        assistance_timeout_seconds=90,
        cleanup_timeout_seconds=5,
        max_dom_bytes=20000,
        navigation=NAVIGATION,
    )
    table.update(more)
    return HumanBrowserConfig.model_validate({k: v for k, v in table.items() if v is not None})


def chain(p, *urls):
    hops = []
    for i, url in enumerate(urls):
        hops.append(
            BrowserNavigationHop(
                url=url,
                request_id=f"interception-job-{i}.0",
                redirected_from=hops[-1].request_id if hops else None,
                frame_id="FRAME",
                network_id="NET.1",
            )
        )
    return BrowserNavigationEvidence(
        schema="ghimera.browser-navigation-evidence/1",
        adapter_revision=NAVIGATION["adapter_revision"],
        policy_digest=p.navigation.content_digest(),
        browser_policy_digest=p.content_digest(),
        target_id="TAB1",
        request_url=urls[0],
        final_url=urls[-1],
        hops=hops,
        observation="admitted_before_main_frame_request",
        browser_subresource_requests=None,
    )


def common(p, schema, acquisition, asked, final):
    return dict(
        schema=schema,
        acquisition=acquisition,
        capture_id="c" * 32,
        request_url=asked,
        final_url=final,
        session_id="desk",
        target_id="TAB1",
        policy_digest=p.content_digest(),
        adapter_revision=p.adapter_revision,
        driver_version=p.driver_version,
        browser_version="Chrome/158",
        lifecycle=p.lifecycle,
        network_boundary=p.network_boundary,
        declared_route=p.declared_route,
        route_verification="operator_declaration_only",
        browser_subresource_bytes=None,
        browser_subresource_requests=None,
    )


def keep(name, p, evidence, body=b""):
    if body:
        evidence.validate_policy(p)
        validate_browser_body(body, evidence)
    out.append(
        dict(
            name=name,
            shape=type(evidence).__name__,
            policy=p.model_dump_json(),
            policy_digest=p.content_digest(),
            evidence=evidence.model_dump_json(),
            body=base64.b64encode(body).decode(),
        )
    )


def page(p, asked, final, **more):
    record = common(p, "ghimera.human-browser-evidence/1", "browser_dom", asked, final)
    record.update(content_type="text/html", dom_sha256=sha(DOM), dom_bytes=len(DOM), assistance=())
    record.update(collector_dom_bytes_read=len(DOM))
    if p.navigation:
        record.update(navigation=chain(p, *([asked] if asked == final else [asked, final])))
    return HumanBrowserEvidence(**{**record, **more})


checked = policy()
keep("a redirected page", checked, page(checked, A, B), DOM)
helped = AssistanceObservation(
    request=BrowserAssistanceRequest(
        schema="ghimera.browser-assistance/1",
        capture_id="c" * 32,
        attempt=1,
        request_url=A,
        final_url=LOGIN,
        session_id="desk",
        target_id="TAB1",
        policy_digest=checked.content_digest(),
        reason="login_wall",
        observed_dom_sha256=sha(b"login"),
        observed_dom_bytes=5,
        deadline_unix_seconds=1796808000.25,
        navigation=chain(checked, A, LOGIN),
    ),
    action="resume",
)
keep("a page after a login", checked, page(checked, A, A, assistance=(helped,), collector_dom_bytes_read=len(DOM) + 5), DOM)

plain = policy(
    navigation=None, adapter="patchright_cdp", control_endpoint="ws://127.0.0.1:9222/devtools/browser/AB-1"
)
keep("a page of an unchecked browser", plain, page(plain, A, B), DOM)

turn = dict(source_url=SITE + "/research?page=2", navigation_url=SITE + "/research?page=1", selector="a[rel='next']")
turning = policy(pagination=[turn])
turned = BrowserPaginationEvidence(
    action=turn,
    landing_navigation=chain(turning, turn["navigation_url"]),
    landing_dom=LANDING,
    landing_dom_sha256=sha(LANDING),
)
keep(
    "a page reached by a click",
    turning,
    page(turning, turn["source_url"], turn["source_url"], pagination=turned, collector_dom_bytes_read=len(DOM) + len(LANDING)),
    DOM,
)

action = dict(
    source_url=SITE + "/research/r.pdf",
    navigation_url=SITE + "/research/r",
    selector="a#get",
    content_type="application/pdf",
)
files = policy(
    downloads=dict(
        schema="ghimera.browser-downloads/1",
        adapter_revision="ghimera-patchright-download-stream/1",
        max_file_bytes=5000,
        read_chunk_bytes=100,
        actions=[action],
        navigation_content_types=[DOCX, "application/pdf"],
        inline=dict(
            schema="ghimera.browser-inline/1",
            adapter_revision="ghimera-browser-fetch-stream/1",
            content_types=["application/pdf"],
        ),
    )
)


def download(asked, final, body, mime, seen, **more):
    record = common(files, "ghimera.browser-download-evidence/1", "browser_download", asked, final)
    record.update(
        navigation_url=asked,
        initiator_url=None,
        download_adapter_revision=files.downloads.adapter_revision,
        browser_download_bytes=None,
        content_type=mime,
        media_observation=seen,
        file_sha256=sha(body),
        file_bytes=len(body),
        collector_file_bytes_read=len(body),
        collector_dom_bytes_read=0,
        assistance=(),
        navigation=chain(files, *([asked] if asked == final else [asked, final])),
    )
    return BrowserDownloadEvidence(**{**record, **more})


keep(
    "a file by a click",
    files,
    download(
        action["source_url"],
        action["source_url"],
        PDF,
        "application/pdf",
        "pdf_header_at_start",
        navigation_url=action["navigation_url"],
        initiator_url=action["navigation_url"],
        landing_navigation=chain(files, action["navigation_url"]),
        collector_dom_bytes_read=50,
    ),
    PDF,
)
packed = io.BytesIO()
with zipfile.ZipFile(packed, "w") as archive:
    archive.writestr(zipfile.ZipInfo("[Content_Types].xml"), "<x/>")
    archive.writestr(zipfile.ZipInfo("word/document.xml"), "<y/>")
document = packed.getvalue()
keep(
    "a file by its address",
    files,
    download(SITE + "/research/f", SITE + "/research/f.docx", document, DOCX, "docx_archive_members"),
    document,
)
shown = SITE + "/research/shown"
keep(
    "a file shown in the page",
    files,
    BrowserResponseEvidence(
        **common(files, "ghimera.browser-response-evidence/1", "browser_response", shown, shown),
        document_url=shown,
        response_adapter_revision="ghimera-browser-fetch-stream/1",
        browser_fetch_bytes=None,
        navigation_status=200,
        navigation_content_type="application/pdf; x=1",
        response_status=200,
        response_content_type="Application/PDF",
        content_type="application/pdf",
        media_observation="pdf_header_at_start",
        file_sha256=sha(PDF),
        file_bytes=len(PDF),
        collector_file_bytes_read=len(PDF),
        navigation=chain(files, shown),
    ),
    PDF,
)

tor = dict(
    schema="ghimera.browser-tor/1",
    proxy_url="socks5://127.0.0.1:9150",
    probe_url=PROBE,
    max_probe_bytes=4096,
    required_resolver_rule="MAP * ~NOTFOUND, EXCLUDE 127.0.0.1",
)
through = policy(
    declared_route="tor",
    tor_verification=tor,
    origins=[
        dict(origin=SITE, path_prefixes=["/research"], allow_http=False),
        dict(origin="https://check.torproject.org", path_prefixes=["/api/ip"], allow_http=False),
    ],
)
said = b'{"IsTor":true,"IP":"185.220.101.4"}'
proof = BrowserTorEvidence(
    policy=tor,
    target_id="TAB1",
    probe_sha256=sha(said),
    probe_body=said,
    native_proxy_flags_verified=True,
    navigation=chain(through, PROBE),
    network=dict(requestId="NET.1", type="Document", response=dict(url=PROBE, status=200, mimeType="application/json")),
)
keep(
    "a page through Tor",
    through,
    page(through, A, A, tor=proof, route_verification="native_proxy_and_tor_probe", collector_dom_bytes_read=len(DOM) + len(said)),
    DOM,
)

sealed = BrowserConfig(
    schema="chimera.browser/1",
    engine="patchright",
    executable="/srv/chrome",
    executable_sha256="1" * 64,
    isolator="/usr/bin/bwrap",
    work_directory="/srv/work",
    sandbox_work_directory="/run/chimera",
    max_workers=2,
    timeout_seconds=30,
    cleanup_timeout_seconds=5,
    max_input_bytes=1000,
    max_rendered_bytes=1000,
    max_protocol_bytes=8000,
    max_diagnostic_bytes=100,
    max_resources=5,
    resource_types=("script", "fetch"),
    resource_content_types=("text/javascript",),
    settle_seconds=0.5,
    viewport_width=1280,
    viewport_height=800,
)


def resource(path, kind, **more):
    return RenderResource(url=SITE + path, method="GET", resource_type=kind, final_url=SITE + path, **more)


rendered = RenderResult(
    schema="chimera.browser-render/1",
    source_url=A,
    source_sha256=sha(b"x"),
    html=DOM,
    html_sha256=sha(DOM),
    config_digest=sealed.content_digest(),
    browser_sha256="1" * 64,
    driver_revision="patchright@1.63.0",
    network_isolation="linux_network_namespace",
    parent_network_namespace="net:[1]",
    worker_network_namespace="net:[2]",
    resources=(
        resource("/m.js", "script", status=302, content_type="text/html", source_sha256=sha(b""), headers=(("Location", "/a.js"),)),
        resource("/a.js", "script", status=200, content_type="text/javascript", body=b"1;", source_sha256=sha(b"1;"), redirected_from=0),
        RenderResource(url=SITE + "/p", method="POST", resource_type="fetch", refusal="out_of_scope"),
    ),
)
rendered.validate_policy(sealed, max_redirects=1)
keep("a rendered page", sealed, rendered)

Path(sys.argv[1]).write_text(json.dumps(out, ensure_ascii=False, indent=0) + "\n", encoding="utf-8")
