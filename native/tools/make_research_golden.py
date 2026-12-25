"""Writes tests/fixtures/research_golden.json: whole research runs of the Python core, from the
question to the reviewed answer, for the C++ core to run again and get the same log and result.

Run from the repository root: PYTHONPATH=src:. python native/tools/make_research_golden.py [FILE [DEBUG]]
Pages, vectors, searches and every model's replies are made up here; no server is contacted.
"""

import asyncio
import base64
import gzip
import itertools
import json
import re
import sys
import tempfile
import types
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).parent))

from make_run_golden import (  # noqa: E402
    CONTEXT,
    HOST,
    OFF,
    PAGES,
    QUESTION,
    Judge,
    Reader,
    Site,
    Timeless,
    Vectors,
    embedding,
    reading,
    service,
    sha,
    timeless,
    vector,
)

import ghimera.corpus as corpus_module  # noqa: E402
from ghimera import embedding as embedding_module  # noqa: E402
from ghimera import query_work, research  # noqa: E402
from ghimera.corpus_evidence import CorpusEvidenceReader  # noqa: E402
from ghimera.embedding import SelfHostedEncoder  # noqa: E402
from ghimera.embedding_types import unit_vector  # noqa: E402
from ghimera.fetch import FetchLadder  # noqa: E402
from ghimera.loop import GoalLoop  # noqa: E402
from ghimera.model_client import SelfHostedModels  # noqa: E402
from ghimera.research import ResearchLoop  # noqa: E402
from ghimera.research_types import (  # noqa: E402
    ResearchRequest,
    ResearchResult,
    SearchHit,
    SearchResponse,
)
from ghimera.search import GroundedSearch  # noqa: E402
from ghimera.semantic_scoring import EmbeddingScorer  # noqa: E402
from tests.test_c0 import config  # noqa: E402
from tests.test_corpus_evidence import policy as reader_policy  # noqa: E402
from tests.test_encoding_recovery import open_corpus  # noqa: E402
from tests.test_evidence_corpus import config as corpus_config  # noqa: E402
from tests.test_evidence_corpus import harvest  # noqa: E402
from tests.test_research_reuse import reuse_policy  # noqa: E402

KEPT = ("The bureau described ports for years.", "What the lead said of ports.")
BY_URL = {page["url"]: page for page in PAGES}


class Coarse(Vectors):
    """Vectors whose numbers a float holds exactly, as the C++ store reads them."""

    async def post(self, body: bytes):
        answer = await super().post(body)
        reply = json.loads(answer.body)
        for row, text in zip(reply["data"], json.loads(body)["input"], strict=True):
            row["embedding"] = [round(x * 256) / 256 for x in vector(text)]
        return type(answer)(200, json.dumps(reply, separators=(",", ":")).encode(), answer.content_type)


class ExactIndex:
    """In place of faiss, which nothing here needs."""

    def __init__(self, _config: object, vectors: object) -> None:
        self.vectors = tuple(unit_vector(row) for row in vectors)

    def cosine(self, vector: object, position: int) -> float:
        pairs = zip(unit_vector(vector), self.vectors[position], strict=True)
        return max(-1.0, min(1.0, sum(a * b for a, b in pairs)))

    def search(self, vector: object, *, candidates: int) -> object:
        scored = [(i, self.cosine(vector, i)) for i in range(len(self.vectors))]
        return tuple(sorted(scored, key=lambda row: (-row[1], row[0]))[:candidates])


class Search(GroundedSearch):
    name = "searxng"
    revision = "search-api/1"

    def __init__(self, answers: dict[str, list[list[str]]]) -> None:
        self.answers, self.asked = answers, {}

    async def request(self, request):
        found = next((hits for words, hits in self.answers.items() if words in request.query.text), [])
        body = json.dumps(
            {"results": [{"url": url, "title": title, "content": text} for url, title, text in found]},
            ensure_ascii=False,
        )
        self.asked[request.query.text] = body
        return SearchResponse(
            raw=body.encode(),
            hits=tuple(
                SearchHit(url=url, title=title, snippet=text)
                for url, title, text in found[: request.limit]
            ),
        )


class Model(Judge):
    """Each role has replies of its own; `log` holds all as they were given, in order."""

    log: list[object] = []

    def __init__(self, bound: object, replies: list[object]) -> None:
        super().__init__(bound, [])
        self.replies = list(replies)

    async def post(self, body: bytes):
        packet = json.loads(json.loads(body)["messages"][1]["content"])
        if "semantic_recipe" in packet:
            reply = names(packet)
        else:
            reply = self.replies.pop(0) if self.replies else reading()
        if callable(reply):
            reply = reply(body.decode())
        self.left = [reply]
        answer = await super().post(body)
        Model.log.append(self.sent[-1])
        return answer


def names(packet: dict[str, object]) -> dict[str, object]:
    """The bureau and the ports, where a passage has them, and that one runs the other."""
    window = packet["evidence"]["windows"][0]
    text = window["citation"]["quote"]
    found = [word for word in ("bureau", "ports") if word in text]
    return {
        "mentions": [
            {
                "key": word,
                "role": "entity",
                "surface": word,
                "citation_id": window["citation_id"],
                "occurrence": 0,
                "confidence": 0.95,
            }
            for word in found
        ],
        "relations": [
            {
                "rule": "runs",
                "source": "bureau",
                "target": "ports",
                "confidence": 0.9,
                "citation_ids": [window["citation_id"]],
                "valid_from": None,
                "valid_to": None,
            }
        ]
        if len(found) == 2
        else [],
    }


def kept(number: int):
    """A quote of a page of the store."""
    text = KEPT[number]
    return lambda body: {
        "document_id": "doc:" + STORED[number]["sha256"],
        "source_url": STORED[number]["url"],
        "document_sha256": STORED[number]["sha256"],
        "text_sha256": sha(text),
        "start": 0,
        "end": len(text),
        "quote": text,
    }


STORED: list[dict[str, object]] = []


def quote(name: str, words: str) -> dict[str, object]:
    page = BY_URL[HOST + name]
    start = page["text"].index(words)
    return {
        "document_id": "doc:" + sha(page["raw"]),
        "source_url": page["url"],
        "document_sha256": sha(page["raw"]),
        "text_sha256": sha(page["text"]),
        "start": start,
        "end": start + len(words),
        "quote": words,
    }


def plan(*queries: tuple[object, ...]) -> dict[str, object]:
    return {
        "questions": [
            {"id": "q1", "text": "Which ports did the bureau describe?"},
            {"id": "q2", "text": "What was said of lead?"},
        ],
        "queries": [
            {"text": text, "question_ids": list(ids), **({"language": code} if code else {})}
            for text, ids, code in queries
        ],
    }


def assessment(first: list[object], second: list[object]) -> dict[str, object]:
    return {
        "coverage": [
            {
                "question_id": name,
                "status": "answered" if cited else "unresolved",
                "reason": "seen" if cited else "nothing yet",
                "citations": cited,
            }
            for name, cited in (("q1", first), ("q2", second))
        ]
    }


def from_store(make):
    """A reply that quotes the store's pages, which are known once it is filled."""
    return lambda body: make([kept(0)(body), kept(1)(body)])


def graph_followed(body: str) -> dict[str, object]:
    """A plan whose search follows up on the first name it was shown."""
    packet = json.loads(json.loads(body)["messages"][1]["content"])
    made = plan(("the bureau again", Q1, ""), ("lead", Q2, ""))
    made["queries"][0]["graph_refs"] = [packet["graph_context"]["entities"][0]["node"]["id"]]
    return made


def answer(confidence: float = 0.95) -> dict[str, object]:
    return {
        "claims": [
            {
                "text": "The bureau described ports.",
                "question_ids": ["q1"],
                "citations": [quote("a", "Ports of the bureau.")],
            },
            {
                "text": "The lead spoke of ports.",
                "question_ids": ["q2"],
                "citations": [quote("lead", "What the lead said of ports.")],
            },
        ],
        "confidence": confidence,
    }


def review(supported: bool = True):
    def said(body: str) -> dict[str, object]:
        digest = re.search(r'answer_digest\W+([0-9a-f]{64})', body).group(1)
        return {
            "answer_digest": digest,
            "intent_covered": True,
            "reason": "checked",
            "claims": [
                {"index": 0, "verdict": "supported", "reason": "quoted"},
                {"index": 1, "verdict": "supported" if supported else "unsupported", "reason": "so"},
            ],
        }

    return said


RESEARCH = {
    "schema": "chimera.research/1",
    "max_questions": 3,
    "max_queries_per_round": 3,
    "results_per_query": 4,
    "search_concurrency": 1,
    "max_pages_per_round": 4,
    "max_query_chars": 40,
    "max_answer_chars": 2000,
    "max_model_input_chars": 18000,
    "min_answer_confidence": 0.8,
    "require_distinct_reviewer": True,
    "source_policy": "grounded_public",
    "allowed_hosts": [],
    "denied_hosts": ["bad.example"],
    "max_source_hosts": 2,
    "allowed_ports": [80, 443],
    "content_types": ["text/html"],
    "max_depth": 1,
}
JOURNAL = {
    "schema": "chimera.run-journal-config/1",
    "max_record_bytes": 10**6,
    "max_journal_bytes": 10**8,
    "max_summary_bytes": 10**8,
    "max_records": 10**4,
}
MODEL_WORK = {
    "schema": "ghimera.model-work/1",
    "uncertain_policy": "hold",
    "results": {"schema": "ghimera.model-results/1", "max_result_bytes": 100000},
}
GRAPH = {
    "schema": "chimera.graph-config/1",
    "enabled": True,
    "profile": "research",
    "profile_version": "1",
    "identity_namespace": "test",
    "projection_mode": "research",
    "max_batch_bytes": 100_000,
    "max_nodes": 100,
    "max_edges": 200,
    "capture_semantics": False,
    "semantic_min_confidence": 0.8,
    "source_audiences": ["owner"],
    "handling_labels": ["research"],
    "roles": [
        {"name": "intent", "kind": "research_intent"},
        {"name": "source", "kind": "source"},
        {"name": "document", "kind": "content"},
        {"name": "question", "kind": "question"},
        {"name": "query", "kind": "query"},
    ],
    "relations": [
        {
            "name": name,
            "predicate": name,
            "source_roles": [source],
            "target_roles": targets,
            "semantic": False,
        }
        for name, source, targets in (
            ("discovered", "source", ["intent", "document", "query"]),
            ("retrieved", "document", ["source"]),
            ("question_for", "question", ["intent"]),
            ("query_for", "query", ["question"]),
        )
    ],
}
BASE = {k: v for k, v in OFF.items() if k != "dedup"} | {
    "grade_interval": 50,
    "saturation_window": 50,
    "max_links_per_page": 4,
}
SCORING = {
    "schema": "ghimera.scoring/2",
    "reference_source": "intent",
    "window_chars": 120,
    "overlap_chars": 30,
    "max_windows": 4,
    "max_links": 5,
    "keyword_weight": 0.3,
}
RECOVERY = {
    "schema": "ghimera.research-recovery/6",
    "max_snapshot_bytes": 10**7,
    "clock_policy": "include_downtime",
    "tail_policy": "acknowledged_model_return",
    "query_control": "serial_acknowledged",
    "source_acquisition": {
        "schema": "ghimera.source-acquisition-recovery/1",
        "execution": "serial",
        "max_capsule_bytes": 10**7,
    },
}
LEAD = [{"kind": "link", "value": HOST + "lead", "why": "it says so"}]
Q1, Q2 = ("q1",), ("q2",)
RUNS = {
    # Two languages, a plan that is too large, sites that may not be read, an answer that its reviewer refuses.
    "refused_once": {
        "request": {"intent": QUESTION, "seeds": [HOST + "b"], "languages": ["en", "ja"]},
        "changes": {"research": RESEARCH, "dedup": None, "journal": JOURNAL, "model_work": MODEL_WORK},
        "searches": {
            "harbour": [
                [HOST + "start", "Harbour", "the bureau"],
                ["https://bad.example/x", "bad", ""],
                [HOST + "gone", "gone", "x"],
                ["https://third.example/y", "third", ""],
                [HOST + "d", "over the limit of results", ""],
            ],
            "港": [["https://fourth.example/z", "fourth", ""], [HOST + "c", "", "海事局"]],
            "second": [[HOST + "a", "A", "ports"]],
        },
        "replies": {
            "planner": [
                plan(
                    ("harbour bureau ports described by the bureau itself", Q1, "en"),
                    ("港 海事局", Q1, "ja"),
                    ("lead of ports", Q2, "en"),
                    ("another way to say it", Q1, "en"),
                ),
                plan(("second try", Q2, "")),
                plan(("third", Q2, "en"), ("second", Q1, "ja")),
                plan(("fourth", Q2, "")),
            ],
            "judge": [
                503,
                reading("reject"),
                reading(relevance="direct", informs=["q1", "q2", "q9"], follow=LEAD),
                reading(relevance="direct", informs=["q1"], contribution="the ports themselves"),
                reading("hold"),
                reading("hold", names=[{"kind": "person", "text": "The lead"}], informs=["q2"]),
            ],
            "analyst": [
                assessment([quote("start", "spoke about ports")], []),
                assessment([quote("start", "about ports")], [quote("lead", "said of ports")]),
                answer(0.5),
                assessment([quote("a", "Ports of the bureau.")], [quote("lead", "said of ports")]),
                answer(),
                assessment([quote("a", "Ports of the bureau.")], [quote("lead", "said of ports")]),
                answer(),
            ],
            "reviewer": [review(), review(False), review()],
        },
    },
    # Every step in the graph, pages that cite the ones kept, searches and pages kept for a restart.
    "citing_until_nothing_new": {
        "request": {"intent": QUESTION},
        "changes": {
            "research": {**RESEARCH, "max_query_chars": 200, "max_pages_per_round": 6, "max_source_hosts": 4, "saturation_rounds": 1},
            "dedup": None,
            "journal": JOURNAL,
            "model_work": MODEL_WORK,
            "graph": GRAPH,
            "continuation": {
                "schema": "ghimera.continuation/1",
                "max_checkpoint_bytes": 10**7,
                "clock_policy": "include_downtime",
            },
            "research_recovery": RECOVERY,
            "source_work": {
                "schema": "ghimera.source-work/1",
                "max_operations": 100,
                "max_page_bytes": 10**6,
                "max_result_bytes": 10**6,
                "max_operation_bytes": 3 * 10**6,
                "max_store_bytes": 10**8,
                "database_timeout_seconds": 5.0,
                "frontier": {
                    "schema": "ghimera.source-frontier/1",
                    "max_entries": 100,
                    "max_entry_bytes": 10**5,
                    "max_frontier_bytes": 10**7,
                },
            },
            "references": {
                "schema": "chimera.references/1",
                "follow_document_references": False,
                "discover_cited_by": True,
                "outside_scope": "observed_public",
                "denied_hosts": [],
                "max_parents": 8,
                "max_candidates_per_parent": 2,
                "max_queued_per_run": 8,
                "max_extra_hosts": 2,
                "max_hops": 1,
                "cited_by_query_template": '"{title}" "{url}" cited by',
                "max_query_title_chars": 120,
            },
        },
        "searches": {
            '"Page a"': [
                [HOST + "e", "", "ports"],
                ["https://other.example/海/ports", "", "cites it"],
                [HOST + "e", "PORTS", "again"],
            ],
            "cited by": [],
            "bureau": [[HOST + "a", "A", "ports"], [HOST + "b", "B", ""]],
        },
        "replies": {
            "planner": [
                plan(("the bureau", Q1, ""), ("nothing at all", Q2, "")),
                plan(("not known", Q2, "")),
                plan(("still not known", Q2, "")),
                plan(("not known to anyone", Q2, "")),
            ],
            "judge": [reading(relevance="direct"), reading(relevance="unrelated")],
            "analyst": [assessment([quote("a", "Ports of the bureau.")], [])] * 4,
            "reviewer": [],
        },
    },
}
RUNS["from_kept_pages"] = {
    # Pages of earlier runs first, names and relations from every page, and a plan that follows them up.
    "request": {"intent": QUESTION},
    "store": True,
    "changes": {
        "research": {
            **RESEARCH,
            "max_query_chars": 90,
            "max_pages_per_round": 2,
            "max_source_hosts": 4,
            "graph_context": {
                "schema": "ghimera.graph-planning/1",
                "entity_roles": ["entity"],
                "relation_rules": ["runs"],
                "selection": "newest_first",
                "max_entities": 4,
                "max_relations": 2,
                "max_evidence_chars": 1500,
                "max_context_chars": 9000,
            },
        },
        "dedup": None,
        "journal": JOURNAL,
        "model_work": MODEL_WORK,
        "graph": {
            **GRAPH,
            "capture_semantics": True,
            "roles": [*GRAPH["roles"], {"name": "entity", "kind": "entity"}],
            "relations": [
                *GRAPH["relations"],
                *(
                    {
                        "name": name,
                        "predicate": name,
                        "source_roles": [source],
                        "target_roles": ["entity"],
                        "semantic": True,
                    }
                    for name, source in (("mentions", "document"), ("runs", "entity"))
                ),
            ],
        },
        "semantics": {
            "schema": "ghimera.semantics/1",
            "model_role": "analyst",
            "window_chars": 200,
            "max_windows_per_document": 2,
            "max_mentions_per_window": 4,
            "max_relations_per_window": 4,
            "entity_roles": ["entity"],
            "relation_rules": ["runs"],
            "mention_rule": "mentions",
        },
    },
    "searches": {"bureau": [[HOST + "a", "A", "ports"]]},
    "replies": {
        "planner": [plan(("the bureau", Q1, ""), ("nothing at all", Q2, "")), graph_followed],
        "judge": [reading(relevance="direct")],
        "analyst": [
            assessment([], []),
            from_store(lambda s: assessment([quote("a", "Ports of the bureau.")], [])),
            from_store(lambda s: assessment([quote("a", "Ports of the bureau."), s[0]], [s[1]])),
            from_store(
                lambda s: {
                    "claims": [
                        {
                            "text": "The bureau described ports.",
                            "question_ids": ["q1", "q2"],
                            "citations": [s[0], s[1], quote("a", "Ports of the bureau.")],
                        }
                    ],
                    "confidence": 0.9,
                }
            ),
        ],
        "reviewer": [
            lambda body: {**review()(body), "claims": review()(body)["claims"][:1]},
        ],
    },
}
DEBUG: dict[str, object] = {}


def quiet(value: object) -> object:
    """Without what changes from run to run: how long things took, when, and the number of a search."""
    if isinstance(value, dict):
        return {k: "" if k == "operation_id" else quiet(v) for k, v in value.items()}
    return [quiet(v) for v in value] if isinstance(value, list) else value


def store_in(folder: str) -> tuple[object, dict[str, object]]:
    """A store with two pages, its reader, and its files."""
    encoding = {"dimensions": 4, "max_batch_texts": 3, "max_text_chars": 240}
    policy = corpus_config(
        Path(folder),
        9,
        minimum_cosine=-1.0,
        encoder=embedding(10, text_prefix="passage: ", **encoding),
        query_encoder=embedding(10, text_prefix="query: ", **encoding),
        encoding_recovery={
            "schema": "ghimera.encoding-recovery/1",
            "max_calls": 100,
            "max_input_chars": 100000,
            "max_stored_bytes": 5000000,
        },
    )

    def opened(create: bool) -> object:
        return open_corpus(
            policy,
            create=create,
            passage=Coarse(policy.encoder),
            query=Coarse(policy.query_encoder),
        )

    store = opened(True)
    material = asyncio.run(harvest(*(("en", text) for text in KEPT)))
    asyncio.run(store.append(material))
    STORED[:] = [{"url": doc.url, "sha256": doc.sha256} for doc in material.documents]
    store.close()
    files = {
        "config": policy.model_dump(mode="json"),
        "sqlite": base64.b64encode(
            gzip.compress((policy.directory / "corpus.sqlite").read_bytes(), mtime=0)
        ).decode(),
    }
    store = opened(False)
    return CorpusEvidenceReader(reader_policy(store), store), files


def play(name: str, run: dict[str, object], folder: str) -> dict[str, object]:
    judge = service(9, context=CONTEXT)
    bindings = {
        "schema": "chimera.model-bindings/1",
        **{role: judge.model_dump() for role in ("planner", "analyst", "judge")},
        "reviewer": {**judge.model_dump(), "model_id": "second-fixture", "served_model": "second"},
    }
    encoder, questions = (
        embedding(9, dimensions=4, max_batch_texts=3, text_prefix=prefix, max_text_chars=240)
        for prefix in ("passage: ", "query: ")
    )
    changes = dict(run["changes"])
    changes["journal"] = {**JOURNAL, "directory": folder + "/" + name}
    if "graph" in changes:
        changes["graph"] = {**changes["graph"], "sink_path": folder + "/graph"}
    reader, files = store_in(folder) if "store" in run else (None, None)
    if reader is not None:
        changes["research"] = {
            **changes["research"],
            "retained_evidence": reuse_policy(reader).model_dump(mode="json"),
        }
    recipe = config(
        **BASE,
        models=bindings,
        search={
            "schema": "chimera.searxng/1",
            "endpoint": "http://search.example/search",
            "language": "all",
            "safe_search": 1,
            "time_range": "",
        },
        scoring={
            "encoder": encoder.model_dump(mode="json"),
            "query_encoder": questions.model_dump(mode="json"),
            "max_reference_chunks": 5,
            "max_anchor_chars": 12,
            **SCORING,
        },
        **changes,
    )
    Model.log = []
    models = SelfHostedModels.from_config(
        recipe,
        model_http={
            role: Model(getattr(recipe.models, role), run["replies"][role])
            for role in ("planner", "analyst", "reviewer", "judge")
        },
    )
    search = Search(run["searches"])
    loop = ResearchLoop(
        config=recipe,
        collector=GoalLoop(
            config=recipe,
            fetcher=FetchLadder((Site(BY_URL),)),
            extractor=Reader(BY_URL),
            scorer=EmbeddingScorer(
                recipe.scoring,
                SelfHostedEncoder(encoder, http=Vectors(encoder)),
                None,
                query_encoder=SelfHostedEncoder(questions, http=Vectors(questions)),
            ),
            judge=models.judge,
            semantic_extractor=models.analyst if recipe.semantics else None,
            clock=lambda: 0.0,
        ),
        search=search,
        planner=models.planner,
        analyst=models.analyst,
        reviewer=models.reviewer,
        retained_reader=reader,
    )
    run_id = "golden-" + name.replace("_", "-")
    result = asyncio.run(loop.run(ResearchRequest.model_validate(run["request"]), run_id=run_id))
    assert ResearchResult.model_validate_json(result.model_dump_json()) == result
    whole = quiet(timeless(json.loads(result.model_dump_json())))
    if graph := whole["harvest"]["graph"]:  # its settings name the folder it is kept in
        graph["config_digest"], graph["checkpoint"] = "", None
    rows = [
        json.dumps(row, ensure_ascii=False, separators=(",", ":"))
        for row in whole["harvest"].pop("ledger")
    ]
    whole["harvest"]["receipt"].pop("effective_config")
    DEBUG[name] = {"rows": rows, "result": whole}
    written = recipe.model_dump(mode="json", exclude_none=True)
    written.pop("source_sessions", None)
    written["journal"]["directory"] = "FOLDER"
    if "graph" in written:
        written["graph"]["sink_path"] = "GRAPH"
    return {
        "name": name,
        "run_id": run_id,
        "recipe": written,
        "request": run["request"],
        "replies": Model.log,
        "searches": search.asked,
        "store": files,
        "rows": [[json.loads(row)["event"], sha(row)] for row in rows],
        "result": {
            key: sha(json.dumps(value, ensure_ascii=False, separators=(",", ":")))
            if key == "harvest"
            else value
            for key, value in whole.items()
        },
        "graph": whole["harvest"]["graph"] and [
            [node["role"], node["label"]] for node in whole["harvest"]["graph"]["nodes"]
        ],
    }


NUMBERS = itertools.count()
query_work.uuid = SimpleNamespace(uuid4=lambda: SimpleNamespace(hex=f"{next(NUMBERS):032x}"))
corpus_module.NativePassageIndex = ExactIndex
corpus_module.asyncio = embedding_module.asyncio = Timeless()
sys.modules.setdefault("faiss", types.ModuleType("faiss"))
research.time = SimpleNamespace(time=lambda: 1_000_000.0)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        out = {"runs": [play(name, run, folder) for name, run in RUNS.items()]}
    target = (
        Path(sys.argv[1])
        if len(sys.argv) > 1
        else Path(__file__).parents[1] / "tests/fixtures/research_golden.json"
    )
    target.write_text(json.dumps(out, ensure_ascii=False, separators=(",", ":")) + "\n")
    if len(sys.argv) > 2:
        Path(sys.argv[2]).write_text(json.dumps(DEBUG, ensure_ascii=False))
    for name, one in DEBUG.items():
        print(name, one["result"]["status"], one["result"]["stop_reason"], len(one["rows"]))
