"""The Python worker for the native core (``ghimera.worker/1``; docs/WORKER-PROTOCOL.md).

The native core (``native/``, ``ghimera-native``) does fetch, pace, policy, scheduling,
selectors, conversations and the feed sink. What has no native equivalent runs here, in a
child process the core starts with ``--worker "python -m ghimera.native_worker"``:

* ``pdf_text``: a PDF's text layer (pypdfium2, as the watch reads PDFs today);
* ``detect_language``: lingua over a page's text, Traditional and Simplified Chinese told apart;
* ``ground_search``: optional search-provider lookup returning cited URLs for the core to read;
* ``render``: optional isolated HTML rendering with resources fetched by the core;
* ``attended_page``: optional reading through a browser a person keeps open.

One JSON object per line on stdin; one answer per line on stdout, with the request's ``id``.
Only the optional search operation contacts a provider. Every failure is an answer
(``ok: false`` with a ``code``), never a crash of the core.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import json
import os
import sys
from collections.abc import Callable
from pathlib import Path
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from ghimera.search import GroundedSearch

SCHEMA = "ghimera.worker/1"
MAX_PDF_BYTES = 32 * 1024 * 1024
ProtocolOperation = Callable[[dict[str, Any], Callable[[str], bool]], dict[str, Any]]
BrowserResource = Callable[[str, int], dict[str, Any]]


def _pdf_text(args: dict[str, Any]) -> dict[str, Any]:
    from ghimera.watch_extract import _pdf_text as read_pdf

    body = base64.b64decode(args.get("body_b64", ""), validate=True)
    if len(body) > MAX_PDF_BYTES:
        return {"ok": False, "code": "too_large", "detail": f"over {MAX_PDF_BYTES} bytes"}
    links: list[str] = []
    text = read_pdf(body, links=links)
    if text is None:
        return {
            "ok": False,
            "code": "unavailable",
            "detail": "pypdfium2 is not installed or the PDF does not open",
        }
    return {"ok": True, "text": text, "links": links}


def _detect_language(args: dict[str, Any]) -> dict[str, Any]:
    from ghimera.watch_extract import detect_language

    language, source = detect_language(str(args.get("text", "")))
    return {"ok": True, "language": language, "source": source}


def _hello(_args: dict[str, Any], enabled: frozenset[str] | None = None) -> dict[str, Any]:
    ops = ["hello"]
    if enabled is None or "detect_language" in enabled:
        ops.append("detect_language")
    if enabled is not None and "pdf_text" not in enabled:
        return {"ok": True, "ops": ops, "schema": SCHEMA}
    try:
        import pypdfium2  # noqa: F401

        ops.append("pdf_text")
    except ImportError:
        pass
    return {"ok": True, "ops": ops, "schema": SCHEMA}


OPS: dict[str, Callable[[dict[str, Any]], dict[str, Any]]] = {
    "hello": _hello,
    "pdf_text": _pdf_text,
    "detect_language": _detect_language,
}


async def _ground_search(grounding: GroundedSearch, args: dict[str, Any]) -> dict[str, Any]:
    from ghimera.research_types import SearchQuery, SearchRequest
    from ghimera.watch_grounding import GROUNDING_MAX_BYTES, GROUNDING_TIMEOUT_SECONDS

    query, results, timeout = args.get("query"), args.get("results"), args.get("timeout_seconds")
    if (
        not isinstance(query, str)
        or not query.strip()
        or not 3 <= len(query) <= 300
        or type(results) is not int
        or not 1 <= results <= 20
        or not isinstance(timeout, (int, float))
        or isinstance(timeout, bool)
        or not 0 < timeout <= GROUNDING_TIMEOUT_SECONDS
    ):
        return {"ok": False, "code": "bad_request"}
    request = SearchRequest(
        query=SearchQuery(text=query, question_ids=("watch",)),
        limit=results,
        max_bytes=GROUNDING_MAX_BYTES,
        timeout_seconds=timeout,
    )
    async with asyncio.timeout(timeout):
        response = await grounding.request(request)
    if len(response.raw) > request.max_bytes or len(response.hits) > request.limit:
        return {"ok": False, "code": "invalid_response"}
    return {
        "ok": True,
        "provider": "/".join(grounding.identity),
        "leads": [
            {"url": hit.url, "title": hit.title[:1024]}
            for hit in response.hits
            if len(hit.url.encode()) <= 16384
        ],
    }


def answer(
    line: str,
    *,
    ground_search: Callable[[dict[str, Any]], dict[str, Any]] | None = None,
    protocols: dict[str, ProtocolOperation] | None = None,
    permission: Callable[[str, str], bool] | None = None,
    render: Callable[[dict[str, Any], BrowserResource], dict[str, Any]] | None = None,
    resource: Callable[[str, str, int], dict[str, Any]] | None = None,
    document_timeout_seconds: float | None = None,
    document_policy_digests: tuple[str, ...] = (),
    enabled: frozenset[str] | None = None,
) -> dict[str, Any]:
    try:
        request = json.loads(line)
    except json.JSONDecodeError:
        return {
            "schema": SCHEMA,
            "id": "",
            "ok": False,
            "code": "bad_request",
            "detail": "not JSON",
        }
    if not isinstance(request, dict):
        return {
            "schema": SCHEMA,
            "id": "",
            "ok": False,
            "code": "bad_request",
            "detail": "expected an object",
        }
    rid = str(request.get("id", ""))
    if request.get("schema") != SCHEMA:
        return {
            "schema": SCHEMA,
            "id": rid,
            "ok": False,
            "code": "wrong_schema",
            "detail": f"is {SCHEMA}",
        }
    name = str(request.get("op", ""))
    extension = (protocols or {}).get(name)
    op = ground_search if name == "ground_search" else OPS.get(name)
    handles_render = name == "render" and render is not None and resource is not None
    if enabled is not None and name != "hello" and name not in enabled:
        return {"schema": SCHEMA, "id": rid, "ok": False, "code": "operation_disabled"}
    if op is None and extension is None and not handles_render:
        return {
            "schema": SCHEMA,
            "id": rid,
            "ok": False,
            "code": "unknown_op",
            "detail": str(request.get("op"))[:64],
        }
    try:
        if extension is not None:
            result = extension(
                request, lambda method: permission is not None and permission(rid, method)
            )
        elif name == "render" and render is not None and resource is not None:
            result = render(request, lambda url, maximum: resource(rid, url, maximum))
        else:
            assert op is not None
            result = _hello(request, enabled) if name == "hello" else op(request)
        if name == "hello":
            if ground_search is not None:
                result["ops"].append("ground_search")
            if render is not None and resource is not None:
                result["ops"].append("render")
            result["ops"].extend(sorted(protocols or {}))
            if enabled is not None:
                result["ops"] = [op for op in result["ops"] if op == "hello" or op in enabled]
            if enabled is not None and "read_document" not in enabled:
                return {"schema": SCHEMA, "id": rid, **result}
            if document_timeout_seconds is not None:
                result["document_timeout_seconds"] = document_timeout_seconds
            if document_policy_digests:
                result["document_policy_digests"] = list(document_policy_digests)
    except Exception as error:  # an op's failure is an answer, never the worker's death
        result = {"ok": False, "code": "op_failed"}
        if name not in {"ground_search", "render"} and extension is None:
            result["detail"] = f"{type(error).__name__}: {str(error)[:200]}"
    return {"schema": SCHEMA, "id": rid, **result}


def main(
    argv: list[str] | None = None, *, protocols: dict[str, ProtocolOperation] | None = None
) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--grounding", type=Path, help="private search-provider binding")
    parser.add_argument(
        "--grounding-bearer-env", default="", help="environment variable for the MCP bearer"
    )
    parser.add_argument("--browser-config", type=Path, help="private Ghimera browser configuration")
    parser.add_argument(
        "--document-config",
        type=Path,
        action="append",
        default=[],
        help="private offline Ghimera document configuration, repeatable",
    )
    parser.add_argument(
        "--attended-browser",
        type=Path,
        help="private [human_browser] binding to a person's open tab",
    )
    parser.add_argument("--only", action="append", help="enable only this operation, repeatable")
    args = parser.parse_args(argv)
    enabled = frozenset(args.only) if args.only else None
    if enabled is not None:
        bindings = {
            "ground_search": args.grounding,
            "render": args.browser_config,
            "read_document": args.document_config,
            "attended_page": args.attended_browser,
        }
        configured = {name for name, value in bindings.items() if value}
        if configured - enabled:
            parser.error("remove bindings for operations excluded by --only")
        if enabled - (set(_hello({}, enabled)["ops"]) | configured | set(protocols or ())):
            parser.error("--only names an unavailable operation or one without its binding")
    bound = {"ground_search", "render", "read_document", "attended_page"}
    if set(protocols or ()) & (OPS.keys() | bound):
        parser.error("protocol capabilities must have distinct names")
    grounding = None
    if args.grounding is not None:
        from ghimera.watch_grounding import grounding_from

        try:
            grounding, _ = grounding_from(args.grounding, os.environ, args.grounding_bearer_env)
        except (OSError, ValueError):
            parser.error("invalid grounding binding")
    renderer = None
    if args.browser_config is not None:
        from ghimera.browser import IsolatedBrowserRenderer
        from ghimera.config import GhimeraConfig
        from ghimera.native_browser import MAX_RESOURCES
        from ghimera.refusals import GhimeraRefused

        try:
            renderer = IsolatedBrowserRenderer(GhimeraConfig.from_toml(args.browser_config))
            if renderer.config.max_resources > MAX_RESOURCES:
                raise ValueError("browser resource cap")
        except (OSError, ValueError, GhimeraRefused):
            parser.error("invalid native browser binding")
    documents: dict[str, DocumentExtractor] = {}
    if args.document_config:
        from ghimera.config import GhimeraConfig
        from ghimera.documents import DocumentExtractor
        from ghimera.refusals import GhimeraRefused

        try:
            for filename in args.document_config:
                config = GhimeraConfig.from_toml(filename)
                if config.document_extraction is None:
                    raise ValueError("document extraction policy missing")
                digest = config.document_extraction.content_digest()
                if digest not in documents:
                    documents[digest] = DocumentExtractor(config)
        except (OSError, ValueError, GhimeraRefused):
            parser.error("invalid native document binding")
    attended = None
    if args.attended_browser is not None:
        from ghimera.attended_browser import attended_from
        from ghimera.refusals import GhimeraRefused

        try:
            attended = attended_from(args.attended_browser)
        except (OSError, ValueError, GhimeraRefused):
            parser.error("invalid attended browser binding")
    with_async_worker = (
        grounding is not None or renderer is not None or attended is not None or bool(documents)
    )
    loop = asyncio.Runner() if with_async_worker else None
    operations = dict(protocols or {})
    document_timeout_seconds = None
    document_policy_digests = tuple(sorted(documents))
    if documents:
        from ghimera.native_document import read_document

        document_timeout_seconds = min(
            max(
                reader.config.timeout_seconds + reader.config.cleanup_timeout_seconds
                for reader in documents.values()
            ),
            86400.0,
        )

        def read(args: dict[str, Any], _permit: Callable[[str], bool]) -> dict[str, Any]:
            assert loop is not None
            digest = args.get("config_digest")
            document = documents.get(digest) if isinstance(digest, str) else None
            if document is None:
                return {"ok": False, "code": "document_config_mismatch"}
            return loop.run(read_document(document, args, max_bytes=MAX_PDF_BYTES))

        operations["read_document"] = read

    if attended is not None:
        from ghimera.attended_browser import attended_page

        def read_attended(args: dict[str, Any], _permit: Callable[[str], bool]) -> dict[str, Any]:
            assert loop is not None
            return loop.run(attended_page(attended, args))

        operations["attended_page"] = read_attended

    def search(request: dict[str, Any]) -> dict[str, Any]:
        assert loop is not None and grounding is not None
        return loop.run(_ground_search(grounding, request))

    def render_page(request: dict[str, Any], fetch: BrowserResource) -> dict[str, Any]:
        from ghimera.native_browser import render

        assert loop is not None and renderer is not None
        return loop.run(render(renderer, request, fetch))

    def browser_resource(rid: str, url: str, maximum: int) -> dict[str, Any]:
        request = {"schema": SCHEMA, "id": rid, "resource": url, "max_bytes": maximum}
        sys.stdout.write(json.dumps(request) + "\n")
        sys.stdout.flush()
        response = json.loads(sys.stdin.readline())
        if (
            not isinstance(response, dict)
            or response.get("schema") != SCHEMA
            or response.get("id") != rid
            or type(response.get("ok")) is not bool
        ):
            raise ValueError("invalid browser resource answer")
        return response

    def permit(rid: str, method: str) -> bool:
        sys.stdout.write(json.dumps({"schema": SCHEMA, "id": rid, "authorize": method}) + "\n")
        sys.stdout.flush()
        response = json.loads(sys.stdin.readline())
        if (
            not isinstance(response, dict)
            or response.get("schema") != SCHEMA
            or response.get("id") != rid
            or type(response.get("granted")) is not bool
        ):
            raise ValueError("invalid protocol authorization")
        return response["granted"] is True

    try:
        for line in sys.stdin:
            if not line.strip():
                continue
            result = answer(
                line,
                enabled=enabled,
                ground_search=search if grounding is not None else None,
                protocols=operations,
                permission=permit,
                render=render_page if renderer is not None else None,
                resource=browser_resource if renderer is not None else None,
                document_timeout_seconds=document_timeout_seconds,
                document_policy_digests=document_policy_digests,
            )
            sys.stdout.write(json.dumps(result, ensure_ascii=False) + "\n")
            sys.stdout.flush()
    except KeyboardInterrupt:
        return 130
    finally:
        if loop is not None:
            loop.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
