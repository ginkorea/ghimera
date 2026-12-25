"""Pass admitted response bytes to the existing offline document extractor."""

import base64
import hashlib
from typing import Any

from ghimera.documents import DocumentExtractor
from ghimera.models import Page
from ghimera.refusals import GhimeraRefused


async def read_document(
    extractor: DocumentExtractor, args: dict[str, Any], *, max_bytes: int
) -> dict[str, Any]:
    config = extractor.config
    if args.get("config_digest") != config.content_digest():
        return {"ok": False, "code": "document_config_mismatch"}
    encoded = args.get("body_b64")
    limit = min(config.max_input_bytes, max_bytes)
    if not isinstance(encoded, str) or len(encoded) > 4 * ((limit + 2) // 3):
        return {"ok": False, "code": "document_input_limit"}
    body = base64.b64decode(encoded, validate=True)
    if not body or len(body) > limit:
        return {"ok": False, "code": "document_input_limit"}
    if hashlib.sha256(body).hexdigest() != args.get("source_sha256") or args.get("status") != 200:
        return {"ok": False, "code": "document_source_mismatch"}
    page = Page(
        url=args["url"],
        final_url=args["final_url"],
        status=args["status"],
        content_type=args["content_type"],
        body=body,
    )
    try:
        result = await extractor.extract(page)
    except GhimeraRefused as error:
        return {"ok": False, "code": error.code.value}
    evidence = result.document_parse
    if evidence is None:
        return {"ok": False, "code": "document_evidence_missing"}
    return {
        "ok": True,
        "title": result.title,
        "text": result.text,
        "language": result.language,
        "links": [link.url for link in result.links],
        "document_parse": evidence.model_dump(mode="json", by_alias=True),
    }
