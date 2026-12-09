"""The Python worker for the native core (``ghimera.worker/1``; docs/WORKER-PROTOCOL.md).

The native core (``native/``, ``ghimera-native``) does fetch, pace, policy, scheduling,
selectors, conversations and the feed sink. What has no native equivalent runs here, in a
child process the core starts with ``--worker "python -m ghimera.native_worker"``:

* ``pdf_text``: a PDF's text layer (pypdfium2, as the watch reads PDFs today);
* ``detect_language``: lingua over a page's text, Traditional and Simplified Chinese told apart;
* ``render``: refused here (``unavailable``) until the browser worker is wired to this protocol.

One JSON object per line on stdin; one answer per line on stdout, with the request's ``id``.
Nothing is fetched here and nothing is written to disk. Every failure is an answer
(``ok: false`` with a ``code``), never a crash of the core.
"""

from __future__ import annotations

import base64
import json
import sys
from typing import Any

SCHEMA = "ghimera.worker/1"
MAX_PDF_BYTES = 32 * 1024 * 1024


def _pdf_text(args: dict[str, Any]) -> dict[str, Any]:
    from ghimera.watch_extract import _pdf_text as read_pdf

    body = base64.b64decode(args.get("body_b64", ""), validate=True)
    if len(body) > MAX_PDF_BYTES:
        return {"ok": False, "code": "too_large", "detail": f"over {MAX_PDF_BYTES} bytes"}
    text = read_pdf(body)
    if text is None:
        return {"ok": False, "code": "unavailable", "detail": "pypdfium2 is not installed or the PDF does not open"}
    return {"ok": True, "text": text}


def _detect_language(args: dict[str, Any]) -> dict[str, Any]:
    from ghimera.watch_extract import detect_language

    language, source = detect_language(str(args.get("text", "")))
    return {"ok": True, "language": language, "source": source}


def _hello(_args: dict[str, Any]) -> dict[str, Any]:
    ops = ["hello", "detect_language"]
    try:
        import pypdfium2  # noqa: F401

        ops.append("pdf_text")
    except ImportError:
        pass
    return {"ok": True, "ops": ops, "schema": SCHEMA}


OPS = {"hello": _hello, "pdf_text": _pdf_text, "detect_language": _detect_language}


def answer(line: str) -> dict[str, Any]:
    try:
        request = json.loads(line)
    except json.JSONDecodeError:
        return {"schema": SCHEMA, "id": "", "ok": False, "code": "bad_request", "detail": "not JSON"}
    rid = str(request.get("id", ""))
    if request.get("schema") != SCHEMA:
        return {"schema": SCHEMA, "id": rid, "ok": False, "code": "wrong_schema", "detail": f"is {SCHEMA}"}
    op = OPS.get(str(request.get("op", "")))
    if op is None:
        return {"schema": SCHEMA, "id": rid, "ok": False, "code": "unknown_op", "detail": str(request.get("op"))[:64]}
    try:
        result = op(request)
    except Exception as error:  # an op's failure is an answer, never the worker's death
        result = {"ok": False, "code": "op_failed", "detail": f"{type(error).__name__}: {str(error)[:200]}"}
    return {"schema": SCHEMA, "id": rid, **result}


def main() -> int:
    for line in sys.stdin:
        if not line.strip():
            continue
        sys.stdout.write(json.dumps(answer(line), ensure_ascii=False) + "\n")
        sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
