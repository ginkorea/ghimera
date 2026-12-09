"""The Python worker the native core starts (ghimera.worker/1)."""

import base64
import json

from ghimera import native_worker


def ask(**request):
    return native_worker.answer(json.dumps({"schema": "ghimera.worker/1", "id": "1", **request}))


def test_hello_lists_the_ops_it_serves():
    found = ask(op="hello")
    assert found["ok"] and "detect_language" in found["ops"] and found["id"] == "1"


def test_every_failure_is_an_answer():
    assert ask(op="nope")["code"] == "unknown_op"
    assert native_worker.answer("not json")["code"] == "bad_request"
    assert native_worker.answer(json.dumps({"schema": "x", "id": "2", "op": "hello"}))["code"] == "wrong_schema"
    broken = ask(op="pdf_text", body_b64="!!!")
    assert broken["ok"] is False and broken["id"] == "1"


def test_pdf_text_refuses_what_is_not_a_pdf():
    found = ask(op="pdf_text", body_b64=base64.b64encode(b"not a pdf").decode())
    assert found["ok"] is False


def test_detect_language_answers_even_when_lingua_is_missing():
    found = ask(op="detect_language", text="這是一段用來測試語言偵測的繁體中文文字，國家與軍隊的新聞報導。")
    assert found["ok"] and found["source"] in ("detected", "undetermined")
