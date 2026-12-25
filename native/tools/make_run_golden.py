"""Writes tests/fixtures/run_golden.json: whole runs of the Python core's collection loop, for the
C++ core to run again and get the same log, row by row.

Run from the repository root: PYTHONPATH=src:. python native/tools/make_run_golden.py [FILE [DEBUG]]
Pages, vectors and the judge's replies are made up here; every server is a function in this file.
"""

import asyncio
import hashlib
import json
import sys
import tempfile
import tomllib
from pathlib import Path
from types import SimpleNamespace

from ghimera import model_client
from ghimera.embedding import SelfHostedEncoder
from ghimera.embedding_types import EmbeddingReferences, EncodingBatch
from ghimera.extraction_config import ExtractionConfig
from ghimera.extraction_types import ExtractionEvidence
from ghimera.fetch import FetchLadder, FetchRoute
from ghimera.journal_types import digest
from ghimera.loop import GoalLoop
from ghimera.model_client import SelfHostedModel
from ghimera.model_http import ModelHttpResponse
from ghimera.models import Extracted, FetchRequest, Goal, LinkCandidate, Page, Scope
from ghimera.refusals import GhimeraRefused, RefusalCode
from ghimera.semantic_scoring import EmbeddingScorer
from tests.test_c0 import config
from tests.test_embedding_scoring import service as embedding
from tests.test_served_models import service

QUESTION = "How did the Harbour Bureau 海事局 describe new PORTS"
HOST = "https://example.org/"
READING = {
    k: v
    for k, v in tomllib.loads(Path("examples/collector.toml").read_text())["extraction"].items()
    if k not in {"locator_drift", "recovery"}
}
sha = lambda value: hashlib.sha256(value.encode() if isinstance(value, str) else value).hexdigest()  # noqa: E731


def vector(text: str) -> list[float]:
    digest = sha(text)
    near = 1.0 if "ports" in text.casefold() else 0.0
    return [
        near + int(digest[:8], 16) / 2**32 - 0.5,
        *(int(digest[i : i + 8], 16) / 2**32 - 0.5 for i in (8, 16, 24)),
    ]


class Vectors:
    def __init__(self, bound: object) -> None:
        self.config = bound

    async def post(self, body: bytes) -> ModelHttpResponse:
        texts = json.loads(body)["input"]
        data = [
            {"object": "embedding", "index": i, "embedding": vector(text)}
            for i, text in enumerate(texts)
        ]
        reply = {
            "object": "list",
            "model": self.config.served_model,
            "data": data,
            "usage": {"prompt_tokens": 4, "total_tokens": 4},
        }
        return ModelHttpResponse(
            200, json.dumps(reply, separators=(",", ":")).encode(), "application/json"
        )


class Judge:
    """Gives the replies in the order they are listed: a reading, a text, or a status alone."""

    def __init__(self, bound: object, replies: list[object]) -> None:
        self.config, self.left, self.sent = bound, list(replies), []

    async def post(self, body: bytes) -> ModelHttpResponse:
        reply = self.left.pop(0)
        if isinstance(reply, int):
            self.sent.append({"status": reply, "body": ""})
            return ModelHttpResponse(reply, b"", "application/json")
        text = reply if isinstance(reply, str) else json.dumps(reply, ensure_ascii=False)
        whole = {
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
        self.sent.append({"status": 200, "body": json.dumps(whole, ensure_ascii=False)})
        return ModelHttpResponse(200, self.sent[-1]["body"].encode(), "application/json")


class Site(FetchRoute):
    name = "http"
    needs_browser = False
    cost = 0

    def __init__(self, pages: dict[str, dict[str, object]]) -> None:
        self.pages = pages

    async def attempt(self, request: FetchRequest) -> Page:
        page = self.pages.get(request.url)
        if page is None:
            raise GhimeraRefused(RefusalCode.FETCH_FAILED, "HTTP 404")
        return Page(
            url=request.url,
            final_url=page["url"],
            status=200,
            content_type="text/html",
            body=page["raw"].encode(),
        )

    def escalation_reason(self, page: Page) -> str | None:
        return None


class Reader:
    revision = "fixture-reader@1"

    def __init__(self, pages: dict[str, dict[str, object]]) -> None:
        self.pages = {(page["url"], page["raw"]): page for page in pages.values()}

    def validate_config(self, _config: object) -> None:
        return None

    async def extract(self, page: Page) -> Extracted:
        found = self.pages[page.final_url, page.body.decode()]
        if not found["text"]:
            raise GhimeraRefused(RefusalCode.EXTRACTION_FAILED, "the page has no text")
        return Extracted(
            title=found["title"],
            text=found["text"],
            language=found["language"],
            canonical_url=found["canonical_url"],
            links=tuple(LinkCandidate(url=url, anchor=anchor) for url, anchor in found["links"]),
            extraction=ExtractionEvidence.model_validate(found["parse"]),
        )


def page(
    name: str,
    text: str,
    links: tuple[tuple[str, str], ...] = (),
    *,
    raw: str = "",
    language: str = "en",
    canonical: str | None = None,
) -> dict[str, object]:
    body = raw or f"<html>{name}: {len(text)}</html>"
    return {
        "url": HOST + name,
        "raw": body,
        "title": "Page " + name,
        "text": text,
        "language": language,
        "canonical_url": canonical,
        "links": [
            [HOST + target if "//" not in target else target, anchor] for target, anchor in links
        ],
        "parse": {
            "schema": "chimera.extraction-evidence/1",
            "source_sha256": sha(body),
            "source_url": HOST + name,
            "text_sha256": sha(text),
            "config_digest": ExtractionConfig.model_validate(READING).content_digest(),
            "parser_revision": "fixture-reader@1",
            "encoding": "utf-8",
            "decode_replacements": 0,
            "selection": "generic",
            "profile_id": None,
            "locators": [],
            "missing_fields": [],
            "declared_language": None,
            "language_confidence": 1.0,
            "language_margin": 1.0,
            "language_sample_chars": len(text),
            "language_hint_disagrees": False,
            "raw_markdown_sha256": sha(text),
            "omitted_links": 0,
            "rendered_sha256": None,
        },
    }


LONG = (
    "The harbour bureau spoke about ports. "
    + "Filler about nothing at all. " * 25
    + "海事局は新しい港について述べた。" * 6
    + " More on PORTS and ships. "
    + "The end. " * 30
)
PAGES = [
    page(
        "start",
        LONG,
        (
            ("a", "New ports"),
            ("b", "Weather"),
            ("a", "again"),
            ("deep/" + "x" * 260 + "?q=1#f", "A long address"),
            ("https://evil.example/x", "ports"),
            ("gone", "ports closed"),
            ("lead", "hidden"),
        ),
    ),
    page(
        "a",
        "Ports of the bureau.\n" * 12,
        (("c", "海事局"), ("start", "home"), ("empty", "ports list")),
    ),
    page("b", "Rain and sun, nothing else. " * 8, (("copy", "ports again"),)),
    page("c", "海事局は港を説明した。" * 20, (), language="ja", canonical=HOST + "c?ref=ports"),
    page("copy", "Ports of the bureau.\n" * 12, (("d", "ports more"),), raw="<html>a: 252</html>"),
    page("lead", "What the lead said of ports. " * 9, (("e", "five"),)),
    page("empty", ""),
    page("d", "Ports and ports. " * 10),
    page("e", "Five things. " * 10),
]
PAGES[1]["raw"] = "<html>a: 252</html>"
PAGES[1]["parse"]["source_sha256"] = PAGES[4]["parse"]["source_sha256"] = sha("<html>a: 252</html>")


def reading(decision: str = "accept", **more: object) -> dict[str, object]:
    return {
        "decision": decision,
        "kind": "news",
        "publisher": "unknown",
        "language": "en",
        "reason": f"said {decision}",
        **more,
    }


CONTEXT = {
    "schema": "chimera.evidence-context/1",
    "max_documents": 3,
    "max_chars": 900,
    "window_chars": 300,
    "max_windows_per_document": 3,
    "overlap_chars": 20,
}
RETRY = {
    "schema": "ghimera.model-retry/1",
    "max_wait_seconds": 0.05,
    "initial_backoff_seconds": 0.01,
    "max_backoff_seconds": 0.02,
}
OFF = {"dedup": None, "extraction": READING, "model_retry": RETRY, "min_link_score": 0.1}
RUNS = {
    "by_question": {
        "changes": {**OFF, "grade_interval": 3, "saturation_window": 50, "max_links_per_page": 4},
        "scoring": {
            "schema": "ghimera.scoring/2",
            "reference_source": "intent",
            "window_chars": 120,
            "overlap_chars": 30,
            "max_windows": 4,
            "max_links": 5,
            "keyword_weight": 0.3,
        },
        "replies": [
            reading("hold"),
            503,
            reading(
                relevance="direct",
                follow=[
                    {"kind": "link", "value": HOST + "lead", "why": "it says so"},
                    {"kind": "link", "value": HOST + "made-up"},
                ],
            ),
            "not a reading",
            503,
            {"satisfied": True, "confidence": 0.5, "reason": "not sure"},
            reading("hold"),
            reading("hold"),
            reading(relevance="unrelated"),
            429,
            reading("reject"),
            {"satisfied": True, "confidence": 0.95, "reason": "enough"},
        ],
    },
    "pinned_until_nothing_new": {
        "changes": {
            **OFF,
            "grade_interval": 50,
            "saturation_window": 3,
            "saturation_min_new": 2,
            "max_links_per_page": 9,
        },
        "scoring": {
            "schema": "chimera.scoring/1",
            "window_chars": 200,
            "overlap_chars": 0,
            "max_windows": 9,
            "max_links": 9,
            "keyword_weight": 1.0,
        },
        "replies": [reading() for _ in range(12)],
    },
    "on_passages": {
        "changes": {
            **OFF,
            "grade_interval": 4,
            "saturation_window": 50,
            "max_links_per_page": 9,
            "document_judgment": {
                "schema": "ghimera.document-judgment/3",
                "selection": "scored_native_windows",
                "max_windows": 2,
                "first_look_max_chars": 260,
                "expanded_look_max_chars": 600,
                "padding_chars": 15,
                "incomplete_rejection": "hold",
                "keep_at_or_above": 0.7,
                "prompt_profile": "contribution_relevance",
                "input_layout": "source_first",
            },
            "model_work": {
                "schema": "ghimera.model-work/1",
                "uncertain_policy": "hold",
                "results": {"schema": "ghimera.model-results/1", "max_result_bytes": 100000},
            },
        },
        "scoring": {
            "schema": "ghimera.scoring/2",
            "reference_source": "intent",
            "window_chars": 120,
            "overlap_chars": 30,
            "max_windows": 4,
            "max_links": 5,
            "keyword_weight": 0.3,
        },
        "replies": [
            reading(relevance="unrelated"),
            reading("hold", relevance="supporting"),
            reading(relevance="unrelated"),
            reading(relevance="direct"),
            {"satisfied": False, "confidence": 0.1, "reason": "no"},
            *[reading("reject") for _ in range(12)],
        ],
    },
    "kept_vectors": {
        "changes": {**OFF, "grade_interval": 50, "saturation_window": 50, "max_links_per_page": 9},
        "scoring": {
            "schema": "ghimera.scoring/3",
            "reference_source": "intent",
            "window_chars": 120,
            "overlap_chars": 30,
            "max_windows": 4,
            "max_links": 5,
            "keyword_weight": 0.3,
            "run_encoding_recovery": {
                "schema": "ghimera.run-encoding-recovery/1",
                "max_result_bytes": 100000,
                "unknown_policy": "hold",
            },
        },
        "replies": [reading() for _ in range(12)],
    },
}


def timeless(value: object) -> object:
    """Without the clock, and without the words of a refusal, which each core has its own."""
    if isinstance(value, dict):
        same = {
            key: 0.0 if key == "latency_seconds" else "" if key == "detail" else timeless(item)
            for key, item in value.items()
        }
        if "result" in same and "result_sha256" in same:
            same["result_sha256"] = sha(
                EncodingBatch.model_validate(same["result"]).model_dump_json()
            )
        return same
    return [timeless(item) for item in value] if isinstance(value, list) else value


def play(name: str, run: dict[str, object], folder: str) -> dict[str, object]:
    pages = {item["url"]: item for item in PAGES}
    judge = service(9, context=CONTEXT)
    encoder = embedding(
        9, dimensions=4, max_batch_texts=3, text_prefix="passage: ", max_text_chars=240
    )
    questions = embedding(
        9, dimensions=4, max_batch_texts=3, text_prefix="query: ", max_text_chars=240
    )
    references = None
    scoring = {
        "encoder": encoder.model_dump(mode="json"),
        "max_reference_chunks": 5,
        "max_anchor_chars": 12,
        **run["scoring"],
    }
    if scoring["schema"] == "chimera.scoring/1":
        chunks = [
            {"source_id": f"shelf:{i}", "text_sha256": sha(text), "vector": vector(text)}
            for i, text in enumerate(("ports", "ships", "harbour"))
        ]
        references = EmbeddingReferences.model_validate(
            {
                "schema": "chimera.embedding-references/1",
                "model_id": encoder.model_id,
                "revision": encoder.revision,
                "text_prefix": encoder.text_prefix,
                "dimensions": 4,
                "chunks": chunks,
            }
        )
        scoring["references_sha256"] = references.sha256
    else:
        scoring["query_encoder"] = questions.model_dump(mode="json")
    changes = {"scoring": scoring, **run["changes"]}
    if "run_encoding_recovery" in scoring:
        changes["journal"] = {}
    if "model_work" in changes:
        changes["journal"] = {}
        changes["models"] = {
            "schema": "chimera.model-bindings/1",
            **{role: judge.model_dump() for role in ("judge", "planner", "analyst", "reviewer")},
        }
    if "journal" in changes:
        changes["journal"] = {
            "schema": "chimera.run-journal-config/1",
            "directory": folder,
            "max_record_bytes": 10**6,
            "max_journal_bytes": 10**8,
            "max_summary_bytes": 10**8,
            "max_records": 10**4,
        }
    recipe = config(**changes)
    wire = Judge(judge, run["replies"])
    loop = GoalLoop(
        config=recipe,
        fetcher=FetchLadder((Site(pages),)),
        extractor=Reader(pages),
        scorer=EmbeddingScorer(
            recipe.scoring,
            SelfHostedEncoder(encoder, http=Vectors(encoder)),
            references,
            query_encoder=SelfHostedEncoder(questions, http=Vectors(questions))
            if references is None
            else None,
        ),
        judge=SelfHostedModel(recipe, judge, http=wire),
        clock=lambda: 0.0,
    )
    goal = Goal(text=QUESTION, seeds=(HOST + "start",))
    scope = Scope(allowed_hosts=("example.org",), max_depth=2, content_types=("text/html",))

    async def collected() -> tuple[object, ...]:
        session = await loop.open(
            goal, run_id="golden-" + name.replace("_", "-") if "journal" in changes else None
        )
        stop = await loop.collect(session, scope, goal.seeds)
        return stop, session

    stop, session = asyncio.run(collected())
    rows = [
        json.dumps(
            timeless(json.loads(row.model_dump_json())), ensure_ascii=False, separators=(",", ":")
        )
        for row in session.ledger.snapshot()
    ]
    DEBUG[name] = rows
    keys = (
        "grade_interval",
        "grade_threshold",
        "saturation_window",
        "saturation_min_new",
        "max_links_per_page",
        "min_link_score",
        "model_retry",
        "document_judgment",
        "scoring",
        "model_work",
    )
    whole = recipe.model_dump(mode="json")
    header = digest(session.ledger.run_header(recipe)) if "journal" in changes else ""
    return {
        "name": name,
        "header_sha256": header,
        "recipe": {key: whole[key] for key in keys if whole.get(key) is not None},
        "judge": judge.model_dump(mode="json"),
        "references": references.model_dump(mode="json") if references else None,
        "replies": wire.sent,
        "stop": stop,
        "rows": [[json.loads(row)["event"], sha(row)] for row in rows],
        "pages": [
            [
                doc.url,
                list(doc.duplicate_urls),
                doc.verdict.decision,
                doc.verdict.grade,
                "" if doc.verdict.grade == "unjudged" else doc.verdict.reason,
            ]
            for doc in session.documents
        ],
        "followed": session.followed_leads,
        "spend": [
            session.spend.fetches,
            session.spend.bytes_read,
            session.spend.judge_calls,
            session.spend.encoding_calls,
            session.spend.encoding_chars,
        ],
        "state": session.checkpoint_state().model_dump(mode="json"),
    }


DEBUG: dict[str, object] = {}


class Timeless:
    """asyncio for the model client. A kept answer holds how long its call took, and its digest goes
    into later rows, so no call takes any time here."""

    def __getattr__(self, name: str) -> object:
        return getattr(asyncio, name)

    def get_running_loop(self) -> object:
        return SimpleNamespace(time=lambda: 0.0)


model_client.asyncio = Timeless()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        out = {
            "question": QUESTION,
            "pages": PAGES,
            "runs": [play(name, run, folder) for name, run in RUNS.items()],
        }
    target = (
        Path(sys.argv[1])
        if len(sys.argv) > 1
        else Path(__file__).parents[1] / "tests/fixtures/run_golden.json"
    )
    target.write_text(json.dumps(out, ensure_ascii=False, separators=(",", ":")) + "\n")
    if len(sys.argv) > 2:
        Path(sys.argv[2]).write_text(json.dumps(DEBUG, ensure_ascii=False))
