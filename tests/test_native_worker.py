"""The Python worker the native core starts (ghimera.worker/1)."""

import base64
import hashlib
import importlib.util
import io
import json
import sys

import pytest

from ghimera import native_worker
from ghimera.research_types import SearchHit, SearchResponse
from ghimera.watch_grounding import GROUNDING_MAX_BYTES


def ask(**request):
    return native_worker.answer(json.dumps({"schema": "ghimera.worker/1", "id": "1", **request}))


def test_hello_lists_the_ops_it_serves():
    found = ask(op="hello")
    assert found["ok"] and "detect_language" in found["ops"] and found["id"] == "1"


def test_every_failure_is_an_answer():
    assert ask(op="nope")["code"] == "unknown_op"
    assert native_worker.answer("not json")["code"] == "bad_request"
    assert native_worker.answer("[]")["code"] == "bad_request"
    assert (
        native_worker.answer(json.dumps({"schema": "x", "id": "2", "op": "hello"}))["code"]
        == "wrong_schema"
    )
    broken = ask(op="pdf_text", body_b64="!!!")
    assert broken["ok"] is False and broken["id"] == "1"


def test_pdf_text_refuses_what_is_not_a_pdf():
    found = ask(op="pdf_text", body_b64=base64.b64encode(b"not a pdf").decode())
    assert found["ok"] is False


def test_pdf_text_retains_authored_uri_annotations():
    pytest.importorskip("pypdfium2")
    from tests.test_document_extraction import native_pdf

    reference = "https://citation.example.test/notice?x=1#section"
    body = native_pdf(links=(reference, "file:///unsafe", reference))
    found = ask(op="pdf_text", body_b64=base64.b64encode(body).decode())
    assert found["ok"]
    assert "terminal construction" in found["text"]
    assert found["links"] == [reference]


def test_document_worker_uses_verified_bytes_and_the_existing_parser(monkeypatch, capsys, tmp_path):
    if importlib.util.find_spec("docling") is None:
        pytest.skip("the offline document dependency is unavailable")
    from tests.test_document_extraction import config, docx

    binding = config(tmp_path / "previous", timeout_seconds=240.0)
    replacement = config(tmp_path / "replacement", timeout_seconds=45.0)
    bindings = {"previous.toml": binding, "replacement.toml": replacement}
    monkeypatch.setattr("ghimera.config.GhimeraConfig.from_toml", lambda path: bindings[path.name])
    content = docx()
    url = "https://document.test/report.docx"
    digest = hashlib.sha256(content).hexdigest()
    request = {
        "op": "read_document",
        "url": url,
        "final_url": url,
        "status": 200,
        "content_type": "application/vnd.openxmlformats-officedocument.wordprocessingml.document",
        "body_b64": base64.b64encode(content).decode(),
        "source_sha256": digest,
        "config_digest": binding.document_extraction.content_digest(),
    }
    unbound = ask(op="hello")
    assert "read_document" not in unbound["ops"] and "document_timeout_seconds" not in unbound
    assert "document_policy_digests" not in unbound
    inputs = [
        {"op": "hello"},
        {**request, "source_sha256": "1" * 64},
        {**request, "config_digest": "2" * 64},
        request,
        {**request, "config_digest": replacement.document_extraction.content_digest()},
    ]
    lines = (
        json.dumps({"schema": native_worker.SCHEMA, "id": str(i), **item})
        for i, item in enumerate(inputs)
    )
    monkeypatch.setattr(sys, "stdin", io.StringIO("\n".join(lines)))
    assert (
        native_worker.main(
            [
                "--document-config",
                str(tmp_path / "previous.toml"),
                "--document-config",
                str(tmp_path / "replacement.toml"),
            ]
        )
        == 0
    )
    hello, wrong_body, wrong_policy, result, rotated = map(
        json.loads, capsys.readouterr().out.splitlines()
    )
    assert "read_document" in hello["ops"]
    assert hello["document_timeout_seconds"] == 245.0
    assert hello["document_policy_digests"] == sorted(
        [
            binding.document_extraction.content_digest(),
            replacement.document_extraction.content_digest(),
        ]
    )
    assert wrong_body["code"] == "document_source_mismatch"
    assert wrong_policy["code"] == "document_config_mismatch"
    assert result["ok"] and result["title"] == "Port infrastructure report"
    assert "https://example.org/appendix.pdf" in result["links"]
    evidence = result["document_parse"]
    assert evidence["source_sha256"] == digest and evidence["source_url"] == url
    assert evidence["text_sha256"] == hashlib.sha256(result["text"].encode()).hexdigest()
    assert evidence["pipeline"] == "docx"
    assert rotated["ok"] and rotated["text"] == result["text"]
    assert (
        rotated["document_parse"]["config_digest"]
        == replacement.document_extraction.content_digest()
    )


def test_detect_language_answers_even_when_lingua_is_missing():
    found = ask(
        op="detect_language", text="這是一段用來測試語言偵測的繁體中文文字，國家與軍隊的新聞報導。"
    )
    assert found["ok"] and found["source"] in ("detected", "undetermined")


def test_grounding_worker_is_opt_in_and_returns_only_bounded_leads(monkeypatch, capsys, tmp_path):
    assert "ground_search" not in ask(op="hello")["ops"]
    assert ask(op="ground_search")["code"] == "unknown_op"

    class Provider:
        identity = ("fixture", "1")

        async def request(self, request):
            assert request.query.text == "Find a public event"
            assert request.query.question_ids == ("watch",)
            assert request.max_bytes == GROUNDING_MAX_BYTES
            assert request.limit == 1 and request.timeout_seconds == 2.0
            return SearchResponse(
                raw=b"private provider response",
                hits=(
                    SearchHit(url="https://citation.test/notice", title="Notice", snippet="unused"),
                ),
            )

    binding = tmp_path / "binding.toml"
    monkeypatch.setattr("ghimera.watch_grounding.grounding_from", lambda *_: (Provider(), ""))
    inputs = [
        {"op": "hello"},
        {"op": "ground_search", "query": "Find a public event", "results": 1, "timeout_seconds": 2},
        {
            "op": "ground_search",
            "query": "Find a public event",
            "results": 21,
            "timeout_seconds": 2,
        },
    ]
    requests = (
        json.dumps({"schema": native_worker.SCHEMA, "id": str(i), **item})
        for i, item in enumerate(inputs)
    )
    monkeypatch.setattr(sys, "stdin", io.StringIO("\n".join(requests)))
    assert native_worker.main(["--grounding", str(binding)]) == 0
    hello, leads, invalid = (json.loads(line) for line in capsys.readouterr().out.splitlines())
    assert "ground_search" in hello["ops"]
    assert leads == {
        "schema": native_worker.SCHEMA,
        "id": "1",
        "ok": True,
        "provider": "fixture/1",
        "leads": [{"url": "https://citation.test/notice", "title": "Notice"}],
    }
    assert invalid["code"] == "bad_request"


def test_grounding_errors_exclude_provider_details():
    def fail(request):
        raise RuntimeError("provider credentials")

    found = native_worker.answer(
        '{"schema":"ghimera.worker/1","id":"1","op":"ground_search"}', ground_search=fail
    )
    assert found == {"schema": native_worker.SCHEMA, "id": "1", "ok": False, "code": "op_failed"}


def test_browser_worker_requires_a_binding_and_mediates_resources(monkeypatch, capsys, tmp_path):
    assert "render" not in ask(op="hello")["ops"]
    assert ask(op="render")["code"] == "unknown_op"

    class Config:
        max_resources = 2

    class Renderer:
        config = Config()

    async def render(renderer, request, resource):
        assert isinstance(renderer, Renderer)
        assert request["id"] == "page"
        reply = resource("https://fixture.test/app.js", 1024)
        assert reply["ok"] is False
        return {"ok": True, "html": "<p>Rendered</p>"}

    monkeypatch.setattr("ghimera.config.GhimeraConfig.from_toml", lambda _: None)
    monkeypatch.setattr("ghimera.browser.IsolatedBrowserRenderer", lambda _: Renderer())
    monkeypatch.setattr("ghimera.native_browser.render", render)
    inputs = (
        {"id": "start", "op": "hello"},
        {"id": "page", "op": "render"},
        {"id": "page", "ok": False},
    )
    lines = "\n".join(json.dumps({"schema": native_worker.SCHEMA, **item}) for item in inputs)
    monkeypatch.setattr(sys, "stdin", io.StringIO(lines))
    assert native_worker.main(["--browser-config", str(tmp_path / "private.toml")]) == 0
    hello, resource, result = (json.loads(line) for line in capsys.readouterr().out.splitlines())
    assert "render" in hello["ops"]
    assert resource == {
        "schema": native_worker.SCHEMA,
        "id": "page",
        "resource": "https://fixture.test/app.js",
        "max_bytes": 1024,
    }
    assert result == {
        "schema": native_worker.SCHEMA,
        "id": "page",
        "ok": True,
        "html": "<p>Rendered</p>",
    }


def test_explicit_worker_operations_restrict_both_discovery_and_dispatch(monkeypatch, capsys):
    calls = []

    def custom(request, permit):
        calls.append(request)
        return {"ok": True}

    requests = [
        json.dumps({"schema": native_worker.SCHEMA, "id": "1", "op": name}) + "\n"
        for name in ("hello", "detect_language", "pdf_text", "custom")
    ]
    monkeypatch.setattr(sys, "stdin", io.StringIO("".join(requests)))
    assert native_worker.main(["--only", "detect_language"], protocols={"custom": custom}) == 0
    hello, detected, pdf, extension = map(json.loads, capsys.readouterr().out.splitlines())
    assert hello["ops"] == ["hello", "detect_language"] and detected["ok"]
    assert pdf["code"] == extension["code"] == "operation_disabled" and not calls
    with pytest.raises(SystemExit):
        native_worker.main(["--only", "render"])
    with pytest.raises(SystemExit):
        native_worker.main(["--only", "detect_language", "--browser-config", "unused.toml"])
