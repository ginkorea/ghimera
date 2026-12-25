"""Writes tests/fixtures/ai_golden.json: calls the Python core makes, for the C++ core to make again.

Run from the repository root: PYTHONPATH=src:. python native/tools/make_ai_golden.py [FILE]
Every server is a function in this file. Requests are kept as digests, inputs in full.
"""

import asyncio
import hashlib
import json
import sys
import tomllib
from pathlib import Path

from ghimera.evidence_context import ContextSelector, native_citation
from ghimera.judgment_context import select_scored_spans
from ghimera.judgment_layout import source_first_packet
from ghimera.judgment_types import DocumentJudgmentConfig, ScoredNativeContext
from ghimera.model_citations import citation_id
from ghimera.model_client import PromptInput, SelfHostedModel
from ghimera.model_config import ModelServiceConfig
from ghimera.model_http import ModelHttpResponse
from ghimera.models import Document, Extracted, Goal, Verdict
from ghimera.research_types import (
    AnswerRequest,
    EvidenceRequest,
    PlanningRequest,
    Question,
    ReadingNote,
    ReviewRequest,
)
from ghimera.scoring_types import SimilarityEvidence, WindowSimilarity
from ghimera.semantic_batching import bind_proposal_dates, bound_review_schema
from ghimera.semantic_quotes import bind_quote_schema, native_quote_templates
from ghimera.semantic_types import (
    NativeQuoteChoice,
    ReviewSelection,
    SemanticConfig,
    SemanticProposal,
    SemanticVerificationConfig,
)
from ghimera.visual_evidence import image_reading
from tests.test_c0 import config
from tests.test_served_models import service
from tests.test_visual_evidence_graph import image_document

INTENT = "How did Taiwan's Ministry of Defense (國防部) describe the 10/10 speech? 海事局 ports"
PLAIN = {
    "schema": "chimera.evidence-context/1",
    "max_documents": 3,
    "max_chars": 420,
    "window_chars": 120,
    "max_windows_per_document": 2,
    "overlap_chars": 20,
}
sha = lambda text: hashlib.sha256(text.encode() if isinstance(text, str) else text).hexdigest()  # noqa: E731


def page(number: int, title: str, text: str, language: str, **reading: object) -> Document:
    raw = f"<html>{number}</html>".encode()
    verdict = {
        "decision": "accept",
        "kind": "news",
        "publisher": "p",
        "language": language,
        "reason": "r",
    }
    return Document(
        url=f"https://example.org/{number}",
        sha256=sha(raw),
        raw=raw,
        extracted=Extracted(title=title, text=text, language=language),
        verdict=Verdict.model_validate({**verdict, **reading}),
    )


PAGES = (
    page(
        1,
        "Speech",
        "Opening words. " * 9
        + "The ministry of DEFENSE answered the speech in Taiwan. "
        + "More words follow. " * 12,
        "en",
    ),
    page(2, "國防部", "導言。" * 40 + "國防部說明十月十日的演說。😀 " + "結語。" * 60, "zh-Hant"),
    page(3, "Ports", "Harbour traffic grew.\n" * 5, "en"),
    page(4, "Late", "ports " * 30, "en"),
    page(5, "Later", "nothing shared", "en"),
)
QUESTIONS = (
    Question(id="q1", text="What did the ministry say?"),
    Question(id="q2", text="誰回應？"),
)


class Wire:
    def __init__(self, bound: ModelServiceConfig, content: object) -> None:
        self.config, self.content, self.body = bound, content, b""

    async def post(self, body: bytes) -> ModelHttpResponse:
        self.body = body
        content = self.content(json.loads(body)) if callable(self.content) else self.content
        text = content if isinstance(content, str) else json.dumps(content, ensure_ascii=False)
        reply = {
            "id": "x",
            "model": self.config.served_model,
            "choices": [
                {
                    "index": 0,
                    "message": {"role": "assistant", "content": text},
                    "finish_reason": "stop",
                }
            ],
            "usage": {"prompt_tokens": 7, "completion_tokens": 5, "total_tokens": 12},
        }
        return ModelHttpResponse(
            200, json.dumps(reply, ensure_ascii=False).encode(), "application/json"
        )


def dump(value: object) -> object:
    return json.loads(value.model_dump_json()) if hasattr(value, "model_dump_json") else value


CASES: list[dict[str, object]] = []


def case(
    name: str,
    call: object,
    bound: ModelServiceConfig,
    content: object,
    given: dict[str, object],
    **changes: object,
) -> object:
    """Makes the call against a canned reply and keeps the request's digest and the settled result."""
    wire = Wire(bound, content)
    client = SelfHostedModel(config().model_copy(update=changes), bound, http=wire)
    result = asyncio.run(call(client))
    timeless = result.model_copy(
        update={"model_call": result.model_call.model_copy(update={"latency_seconds": 0.0})}
    )
    messages = json.loads(wire.body)["messages"]
    CASES.append(
        {
            "name": name,
            "service": place("services", dump(bound)),
            "reply": json.loads(json.loads(wire_text(wire))["choices"][0]["message"]["content"]),
            "request_sha256": sha(wire.body),
            "system_sha256": sha(messages[0]["content"]),
            "packet_sha256": sha(messages[1]["content"]),
            "result_sha256": sha(timeless.model_dump_json()),
            **given,
        }
    )
    DEBUG[name] = [messages, timeless.model_dump_json()]
    return result


DEBUG: dict[str, object] = {}


def place(name: str, value: object) -> int:
    """Where a value stands in a list of GIVEN: many cases share a service or a recipe."""
    known = GIVEN.setdefault(name, [])
    if value not in known:
        known.append(value)
    return known.index(value)


def wire_text(wire: Wire) -> bytes:
    return asyncio.run(wire.post(wire.body)).body


def windows_of(request: dict[str, object]) -> list[dict[str, object]]:
    return json.loads(request["messages"][1]["content"])["evidence"]["windows"]


def research() -> None:
    full = service(9, context=PLAIN)
    ids = service(
        9,
        context=PLAIN,
        citation_format="template_ids",
        response_format="json_schema",
        require_usage=False,
    )
    think = service(
        9,
        context=PLAIN,
        schema="chimera.model-service/2",
        generation={"schema": "ghimera.local-generation/1", "enable_thinking": False},
    )
    notes = (
        ReadingNote(
            url="https://example.org/1",
            language="en",
            relevance="direct",
            informs=("q1",),
            contribution="says so",
            queries=("ports 海事局",),
        ),
        ReadingNote(url="https://example.org/3", language="en", relevance="background"),
    )
    plan = {
        "questions": [dump(q) for q in QUESTIONS],
        "queries": [
            {"text": "國防部 十月十日", "question_ids": ["q1"], "language": "zh"},
            {"text": "speech", "question_ids": ["q1", "q2"], "graph_refs": []},
        ],
    }
    planning = dict(
        intent=INTENT,
        questions=QUESTIONS,
        documents=PAGES[:2],
        assessment=None,
        max_questions=4,
        max_queries=6,
        max_query_chars=200,
    )
    case("plan", lambda c: c.plan(PlanningRequest(**planning)), full, plan, {"call": "plan"})
    case(
        "plan_languages",
        lambda c: c.plan(PlanningRequest(**planning, languages=("zh", "en"), readings=notes)),
        think,
        plan,
        {"call": "plan", "languages": ["zh", "en"], "readings": [dump(n) for n in notes]},
    )

    def assessed(numbers: bool) -> object:
        def reply(request: dict[str, object]) -> object:
            window = windows_of(request)[0]
            cited = {"citation_id": window["citation_id"]} if numbers else window["citation"]
            return {
                "coverage": [
                    {
                        "question_id": "q1",
                        "status": "answered",
                        "reason": "said",
                        "citations": [cited],
                    },
                    {
                        "question_id": "q2",
                        "status": "unresolved",
                        "reason": "not there",
                        "citations": [],
                    },
                ]
            }

        return reply

    evidence = dict(intent=INTENT, questions=QUESTIONS, documents=PAGES)
    case(
        "assess",
        lambda c: c.assess(EvidenceRequest(**evidence)),
        full,
        assessed(False),
        {"call": "assess"},
    )
    assessment = case(
        "assess_ids",
        lambda c: c.assess(EvidenceRequest(**evidence)),
        ids,
        assessed(True),
        {"call": "assess"},
    )

    def answered(request: dict[str, object]) -> object:
        first = windows_of(request)[0]["citation_id"]
        return {
            "claims": [
                {
                    "text": "It answered. 是",
                    "question_ids": ["q1"],
                    "citations": [{"citation_id": first}],
                }
            ],
            "confidence": 1,
        }

    answer = case(
        "answer_ids",
        lambda c: c.answer(AnswerRequest(**evidence, assessment=assessment)),
        ids,
        answered,
        {"call": "answer", "assessment": dump(assessment)},
    )
    review = {
        "answer_digest": answer.content_digest(),
        "intent_covered": False,
        "reason": "one part is open",
        "claims": [{"index": 0, "verdict": "supported", "reason": "it says so"}],
    }
    case(
        "review",
        lambda c: c.review(ReviewRequest(**evidence, answer=answer)),
        full,
        review,
        {"call": "review", "answer": dump(answer), "answer_digest": answer.content_digest()},
    )
    case(
        "grade",
        lambda c: c.grade(Goal(text=INTENT), PAGES),
        full,
        {"satisfied": True, "confidence": 0.95, "reason": "enough"},
        {"call": "grade"},
    )


READING = {
    "decision": "accept",
    "kind": "news",
    "publisher": "unknown",
    "language": "zh",
    "reason": "about the speech",
    "relevance": "supporting",
    "subject": "the 10/10 speech",
    "informs": ["q1"],
    "contribution": "It reports the answer.",
    "follow": [
        {"kind": "query", "value": "國防部 演說"},
        {"kind": "link", "value": "https://example.org/9", "why": "the speech"},
    ],
    "names": [{"kind": "organisation", "text": "國防部"}],
}


def judging() -> None:
    full = service(9, context=PLAIN)
    for number, second in ((0, False), (1, False), (1, True), (4, False)):
        case(
            f"judge_{number}_{second}",
            lambda c, n=number, s=second: c.document(
                Goal(text=INTENT),
                PAGES[n].extracted,
                second_look=s,
                questions=QUESTIONS if n else (),
            ),
            full,
            READING
            if number
            else {
                k: v
                for k, v in READING.items()
                if k in {"decision", "kind", "publisher", "language", "reason"}
            },
            {"call": "judge", "page": number, "second_look": second, "asks": bool(number)},
        )
    text = PAGES[1].extracted.text
    spans = ((0, 60), (100, 160), (150, 200), (220, 280))
    windows = tuple(
        WindowSimilarity(
            start=a,
            end=b,
            text_sha256=sha(text[a:b]),
            cosine=c,
            reference_source_id="intent:" + sha(INTENT),
            reference_text_sha256=sha(INTENT),
        )
        for (a, b), c in zip(spans, (0.25, 0.9, 0.00001234, -0.5), strict=True)
    )
    scored = SimilarityEvidence(
        schema="chimera.similarity/1",
        text_sha256=sha(text),
        references_sha256="a" * 64,
        goal_sha256=sha(INTENT),
        total_chars=len(text),
        selected_chars=220,
        omitted_chars=len(text) - 220,
        windows=windows,
        links=(),
        omitted_links=0,
        document_cosine=0.9,
    )
    picks = []
    for most, chars, width, padding in (
        (3, 150, 100, 20),
        (1, 100, 100, 0),
        (3, 400, 300, 200),
        (3, 110, 60, 5),
        (2, 400, 120, 40),
    ):
        chosen, omitted = select_scored_spans(
            scored, max_windows=most, max_chars=chars, window_chars=width, padding_chars=padding
        )
        picks.append(
            {"limits": [most, chars, width, padding], "spans": chosen, "omissions": omitted}
        )
    chosen, omitted = select_scored_spans(
        scored, max_windows=3, max_chars=150, window_chars=100, padding_chars=20
    )
    base = {
        "source_url": PAGES[1].url,
        "source_sha256": PAGES[1].sha256,
        "text_sha256": sha(text),
    }
    context = ScoredNativeContext.model_validate(
        {
            "schema": "ghimera.scored-native-context/1",
            **base,
            "goal_sha256": sha(INTENT),
            "references_sha256": "a" * 64,
            "scoring_sequence": 4,
            "scoring_sha256": "b" * 64,
            "scoring_source": {
                "schema": "ghimera.scoring-source/1",
                **base,
                "reading_sequence": 2,
                "reading_sha256": "c" * 64,
            },
            "total_chars": len(text),
            "selected_chars": sum(b - a for a, b in chosen),
            "omitted_chars": len(text) - sum(b - a for a, b in chosen),
            "windows": [
                {
                    "start": a,
                    "end": b,
                    "text": text[a:b],
                    "text_sha256": sha(text[a:b]),
                    "anchors": [dump(w) for w in windows if a <= w.start and w.end <= b],
                }
                for a, b in chosen
            ],
            "omissions": omitted,
        }
    )
    GIVEN.update(
        similarity=dump(scored),
        picks=picks,
        passages=dump(context),
        passages_digest=context.content_digest(),
    )
    for number in "123":
        raw = {
            "schema": "ghimera.document-judgment/" + number,
            "selection": "scored_native_windows",
            "max_windows": 3,
            "first_look_max_chars": 150,
            "expanded_look_max_chars": 400,
            "padding_chars": 20,
            "incomplete_rejection": "hold",
        }
        raw |= {"prompt_profile": "contribution_relevance"} if number != "1" else {}
        raw |= {"input_layout": "source_first"} if number == "3" else {}
        policy = DocumentJudgmentConfig.model_validate(raw)

        async def judged(client: SelfHostedModel) -> Verdict:
            prompt = PromptInput(
                task="verdict",
                intent=INTENT,
                evidence=client._evidence(INTENT, ()),
                questions=QUESTIONS,
                scored_document=context,
                second_look=False,
            )
            return await client._invoke(prompt, Verdict)

        case(
            "passages_" + number,
            judged,
            full,
            READING,
            {"call": "judge_passages", "judgment": policy.schema_version},
            document_judgment=policy,
        )


def contexts() -> None:
    from ghimera.model_config import EvidenceContextConfig

    pictured = image_document()
    GIVEN["pictured"] = {
        "url": pictured.url,
        "raw": pictured.raw.decode(),
        "title": pictured.extracted.title,
        "language": "en",
        "text": pictured.extracted.text,
        "images": [dump(image_reading(image)) for image in pictured.images],
    }
    required = native_citation(PAGES[2], 3, 40)
    out = []
    for limits in (
        (3, 420, 120, 2, 20),
        (1, 200, 120, 5, 0),
        (5, 60, 60, 3, 59),
        (2, 1000, 100, 5, 0),
    ):
        rule = dict(
            zip(
                (
                    "max_documents",
                    "max_chars",
                    "window_chars",
                    "max_windows_per_document",
                    "overlap_chars",
                ),
                limits,
                strict=True,
            )
        )
        policy = EvidenceContextConfig.model_validate(
            {"schema": "chimera.evidence-context/1", **rule}
        )
        for documents, needs in ((PAGES, ()), (PAGES, (required,)), ((pictured, *PAGES[:2]), ())):
            context = ContextSelector(policy).build(INTENT, documents, required=needs)
            out.append(
                {
                    "rules": rule,
                    "pictured": documents[0] is pictured,
                    "required": [dump(c) for c in needs],
                    "json": dump(context),
                    "digest": context.content_digest(),
                }
            )
    GIVEN["contexts"] = out
    GIVEN["citation"] = {"record": dump(required), "id": citation_id(required)}


def semantic() -> None:
    examples = Path("examples")
    full = service(9, context=PLAIN)
    document = page(
        6,
        "Bureau",
        "The Maritime Bureau of Taiwan reports to the Ministry.\nIt met in 2024. The Maritime Bureau agreed.",
        "en",
    )
    text = document.extracted.text
    cite = native_citation(document, 0, len(text))
    evidence = ContextSelector(
        full.context.model_copy(update={"max_documents": 1, "max_windows_per_document": 1})
    ).build(INTENT, (document,), required=(cite,))
    proposal = SemanticProposal.model_validate(
        {
            "mentions": [
                {
                    "key": "m1",
                    "role": "organization",
                    "surface": "Maritime Bureau",
                    "citation_id": citation_id(cite),
                    "occurrence": 0,
                    "confidence": 0.9,
                },
                {
                    "key": "m2",
                    "role": "organization",
                    "surface": "Ministry",
                    "citation_id": citation_id(cite),
                    "occurrence": 0,
                    "confidence": 1,
                },
            ],
            "relations": [
                {
                    "rule": "reports_to",
                    "source": "m1",
                    "target": "m2",
                    "confidence": 0.8,
                    "citation_ids": [citation_id(cite)],
                    "valid_from": "2024-01-01",
                    "valid_to": None,
                },
                {
                    "rule": "reports_to",
                    "source": "m2",
                    "target": "m1",
                    "confidence": 0.1,
                    "citation_ids": [citation_id(cite)],
                    "valid_from": None,
                    "valid_to": None,
                },
            ],
        }
    )
    GIVEN["proposal"] = dump(proposal)
    GIVEN["semantic_page"] = {
        "url": document.url,
        "raw": document.raw.decode(),
        "title": "Bureau",
        "language": "en",
        "text": text,
        "images": [],
    }
    recipes = sorted(examples.glob("semantics*.toml"))
    reviews = sorted(examples.glob("review-*.toml"))
    base = None

    def ask(
        name: str,
        recipe: SemanticConfig,
        output: str,
        reply: object,
        schema: object = None,
        **more: object,
    ) -> None:
        async def call(client: SelfHostedModel) -> object:
            from ghimera import semantic_types

            return await client._invoke(
                PromptInput(
                    task=more.pop("task"),
                    intent=INTENT,
                    evidence=evidence,
                    semantic_recipe=recipe,
                    **more,
                ),
                getattr(semantic_types, output),
            )

        given = {
            k: dump(v) if not isinstance(v, tuple) else [dump(x) for x in v]
            for k, v in more.items()
            if k != "task" and v is not None
        }
        case(
            name,
            call,
            full,
            reply,
            {
                "call": "invoke",
                "task": more["task"],
                "type": output,
                "recipe": place("recipes", dump(recipe)),
                "more": given,
                "schema_sha256": sha(json.dumps(schema, ensure_ascii=False)) if schema else "",
            },
            semantics=recipe,
        )

    for path in recipes:
        raw = tomllib.loads(path.read_text())
        raw = raw.get("semantics", raw)
        recipe = SemanticConfig.model_validate(raw)
        if recipe.schema_version.endswith("/4"):
            base = raw
        ask(
            "extract_" + path.stem,
            recipe,
            "SemanticProposal",
            dump(proposal),
            task="semantic_extract",
        )
    check = {"verdict": "supported", "reason": "it says so"}
    head = {
        "proposal_digest": proposal.content_digest(),
        "coverage": "uncertain",
        "coverage_reason": "one window",
    }
    names = [
        {"key": m.key, "reason": "r", "checks": {"named_entity": check, "role": check}}
        for m in proposal.mentions
    ]
    links = [
        {
            "index": i,
            "reason": "r",
            "checks": {
                "entailment": check,
                "direction": check,
                "validity": {"asserted": i == 0, "assessment": check if i == 0 else None},
            },
        }
        for i in range(2)
    ]
    whole = lambda items: [{**item, "verdict": "supported"} for item in items]  # noqa: E731
    bare = lambda items, key: [
        {key: item[key], "verdict": "supported", "reason": "r"} for item in items
    ]  # noqa: E731
    dated = [
        {
            **item,
            "verdict": "supported",
            "checks": {"entailment": check, "direction": check, "validity": check},
        }
        for item in links
    ]
    limits = {"max_coverage_findings": 3}
    batch = {**limits, "max_mentions_per_call": 4, "max_relations_per_call": 4}
    for number, output, reply in (
        (
            "1",
            "SemanticReview",
            {**head, "mentions": bare(names, "key"), "relations": bare(links, "index")},
        ),
        (
            "2",
            "FactorizedSemanticReview",
            {
                **head,
                "schema": "ghimera.semantic-review/2",
                "mentions": whole(names),
                "relations": dated,
            },
        ),
        (
            "3",
            "GroundedSemanticReview",
            {
                **head,
                "schema": "ghimera.semantic-review/3",
                "mentions": whole(names),
                "relations": whole(links),
                "coverage_findings": [],
            },
        ),
    ):
        verification = {
            "schema": "ghimera.semantic-verification/" + number,
            "model_role": "reviewer",
            **(limits if number == "3" else {}),
        }
        recipe = SemanticConfig.model_validate({**base, "verification": verification})
        ask(
            "review_" + number,
            recipe,
            output,
            reply,
            task="semantic_review",
            semantic_proposal=proposal,
            proposal_digest=proposal.content_digest(),
        )
    templates = native_quote_templates(text, citation_id(cite))
    choices = tuple(
        NativeQuoteChoice(quote_id=item.quote_id, quote=item.quote) for item in templates
    )
    from ghimera import semantic_types
    from ghimera.model_client import model_schema

    for profile in (
        None,
        *(tomllib.loads(path.read_text()).get("prompt_profile") for path in reviews),
    ):
        verification = {
            "schema": "ghimera.semantic-verification/4",
            "model_role": "reviewer",
            **batch,
            **({"prompt_profile": profile} if profile else {}),
        }
        recipe = SemanticConfig.model_validate({**base, "verification": verification})
        quotes = profile in {"native_quote_checks", "compact_native_quote_checks"}
        alone = quotes or profile == "independent_dimension_checks"
        output = (
            "NativeQuotedSemanticReview"
            if quotes
            else "IndependentSemanticReview"
            if alone
            else "GroundedSemanticReview"
        )
        version = "ghimera.semantic-review/" + ("6" if quotes else "5" if alone else "3")
        for selected in (
            ((0, 1), (), False),
            ((), (0, 1), False),
            ((), (1,), False),
            ((), (), True),
        ):
            selection = ReviewSelection(
                schema="ghimera.review-selection/1",
                mention_keys=tuple(("m1", "m2")[i] for i in selected[0]),
                relation_indices=selected[1],
                coverage=selected[2],
            )
            compact = profile == "compact_native_quote_checks"
            schema = model_schema(getattr(semantic_types, output))
            bound_review_schema(schema, selection, 3, dimensions_only=alone)
            if profile not in {None, "assigned_role_checks"}:
                bind_proposal_dates(schema, proposal, selection, dimensions_only=alone)
            if quotes and (not compact or selection.coverage):
                bind_quote_schema(schema, choices if compact else templates)
            mine = [names[i] for i in selected[0]], [links[i] for i in selected[1]]
            reply = {
                **head,
                "schema": version,
                "mentions": mine[0] if alone else whole(mine[0]),
                "relations": mine[1] if alone else whole(mine[1]),
                "coverage_findings": [],
            }
            ask(
                f"part_{profile}_{''.join(map(str, selected[0] or selected[1])) or 'whole'}_{len(selected[0])}",
                recipe,
                output,
                reply,
                schema,
                task="semantic_review",
                semantic_proposal=proposal,
                proposal_digest=proposal.content_digest(),
                semantic_review_selection=selection,
                native_quote_templates=templates if quotes and not compact else None,
                native_quote_choices=choices if compact and selection.coverage else None,
            )


GIVEN: dict[str, object] = {
    "intent": INTENT,
    "questions": [dump(q) for q in QUESTIONS],
    "pages": [
        {
            "url": p.url,
            "raw": p.raw.decode(),
            "title": p.extracted.title,
            "language": p.extracted.language,
            "text": p.extracted.text,
            "images": [],
        }
        for p in PAGES
    ],
}


if __name__ == "__main__":
    research()
    judging()
    contexts()
    semantic()
    assert SemanticVerificationConfig and source_first_packet
    target = (
        Path(sys.argv[1])
        if len(sys.argv) > 1
        else Path(__file__).parents[1] / "tests/fixtures/ai_golden.json"
    )
    target.write_text(
        json.dumps({**GIVEN, "cases": CASES}, ensure_ascii=False, separators=(",", ":")) + "\n"
    )
    if len(sys.argv) > 2:
        Path(sys.argv[2]).write_text(json.dumps(DEBUG, ensure_ascii=False))
