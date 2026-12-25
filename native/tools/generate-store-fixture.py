"""Writes tests/fixtures/store: a store made by the Python Ghimera, and its own answers from it.

Run from the repository root with the Python package's test dependencies:
    PYTHONPATH=src:. python native/tools/generate-store-fixture.py
The encoder is a stand-in (vectors come from a digest of the text), and an exact scan takes the
place of faiss, so nothing here says anything about search quality. The store records the path of
the Python that ran this, so run it by a path that may be public.
"""

import asyncio
import gzip
import hashlib
import json
import shutil
import sys
import tempfile
import types
from pathlib import Path

import ghimera.corpus as corpus_module
from ghimera.corpus import document_passages
from ghimera.corpus_evidence import CorpusEvidenceReader
from ghimera.corpus_search import CorpusLeadSearch
from ghimera.embedding_types import unit_vector
from ghimera.model_http import ModelHttpResponse
from ghimera.models import Document
from ghimera.research_reranking import RunBoundReranker
from ghimera.research_reuse import RetainedResearchSession
from ghimera.retrieval import native_tokens

OUT = Path("native/tests/fixtures/store")


class ExactIndex:
    def __init__(self, config, vectors):
        self.vectors = tuple(unit_vector(row) for row in vectors)

    def cosine(self, vector, position):
        score = sum(a * b for a, b in zip(unit_vector(vector), self.vectors[position], strict=True))
        return max(-1.0, min(1.0, score))

    def search(self, vector, *, candidates):
        scored = [(i, self.cosine(vector, i)) for i in range(len(self.vectors))]
        return tuple(sorted(scored, key=lambda row: (-row[1], row[0]))[:candidates])


corpus_module.NativePassageIndex = ExactIndex
sys.modules.setdefault("faiss", types.ModuleType("faiss"))

from tests.test_corpus_evidence import policy as reader_policy  # noqa: E402
from tests.test_corpus_search import binding, request  # noqa: E402
from tests.test_embedding_scoring import service  # noqa: E402
from tests.test_encoding_reconciliation import decision as reconciliation  # noqa: E402
from tests.test_encoding_reconciliation import interrupted, invocation_id  # noqa: E402
from tests.test_encoding_recovery import open_corpus  # noqa: E402
from tests.test_evidence_corpus import config, harvest  # noqa: E402
from tests.test_hybrid_retrieval import policy as hybrid  # noqa: E402
from tests.test_offline_reranking import ScoresPort, learned_corpus, native_store  # noqa: E402
from tests.test_pdf_transcription_corpus import reviewed_harvest  # noqa: E402
from tests.test_research_reranking import decision, opened, run_config  # noqa: E402
from tests.test_research_reuse import reuse_policy  # noqa: E402

TEXTS = (
    ("en", "The port of Naha handled 1,200 containers in May. Port workers reopened two berths."),
    ("ja", "那覇港は五月に１２００個のコンテナを扱った。港湾労働者は二つの岸壁を再開した。"),
    ("zh", "港口基礎設施研究：那霸港在五月處理了集裝箱。"),
    ("ko", "나하항은 5월에 컨테이너를 처리했다. 항만 연구 보고서."),
    ("th", "ท่าเรือนาฮะเปิดท่าเทียบเรือสองแห่ง"),
    ("ru", "Порт Наха вновь открыл два причала. ПОРТ работает."),
    ("en", "Schools on the island close for the summer."),
)
QUESTIONS = ("port report", "那覇港", "ท่าเรือ", "항만", "порт")
WORDS = (
    "Straße STRASSE ﬁnance ＡＢＣ１２３ x_y don't 3.14 ½ Ⅷ ²",
    "ひらがなカタカナ漢字ｶﾞｷﾞ 〆切 々 ー 𠮷野家 ㍿ ㈱",
    "대한민국 한글 ㄱㄴ 가나다abc",
    "ภาษาไทย ๑๒๓ ພາສາລາວ ភាសាខ្មែរ မြန်မာဘာသာ",
    "العربيّة ١٢٣ हिन्दी বাংলা தமிழ் עִבְרִית Ελληνικά ΣΊΣΥΦΟΣ İstanbul ǅ",
    "a\u0301e\u0301 \u200bzero\u200dwidth 🚢ship カ\u3099 \U0001f1ef 〇一 ㊀ 〡 𝒳𝟘",
)


class Vectors:
    def __init__(self, policy):
        self.config, self.calls = policy, 0

    async def post(self, body):
        self.calls += 1
        asked = json.loads(body)
        rows = [
            {"object": "embedding", "index": i, "embedding": [(b - 127.5) / 128 for b in hashlib.sha256(t.encode()).digest()[: self.config.dimensions]]}
            for i, t in enumerate(asked["input"])
        ]
        usage = {"prompt_tokens": 4, "total_tokens": 4}
        answer = {"object": "list", "model": asked["model"], "data": rows, "usage": usage}
        return ModelHttpResponse(200, json.dumps(answer).encode(), "application/json")


class Interrupted(Vectors):
    async def post(self, body):
        interrupted(body)


def write(name, value):
    text = value if isinstance(value, str) else json.dumps(value, ensure_ascii=False, indent=1)
    (OUT / name).write_bytes(gzip.compress(text.encode(), mtime=0) if name.endswith(".gz") else text.encode())


def keep(directory, name):
    (OUT / name).write_bytes(gzip.compress((directory / "corpus.sqlite").read_bytes(), mtime=0))


def pictured(document):
    """The first page again, with a picture whose words and reviewed claims are kept."""
    raw = json.loads(document.model_dump_json())
    pixels = b"not really a picture"
    sha = hashlib.sha256(pixels).hexdigest()
    region = {"left": 0.1, "top": 0.00001, "right": 0.5, "bottom": 1.0}
    raw["images"] = [
        {
            "schema": "ghimera.image-evidence/1",
            "candidate": {
                "url": "https://source.example/a.png", "parent_url": raw["url"], "parent_sha256": raw["sha256"],
                "element_index": 0, "caption": "", "attributes": "", "declared_width": None, "declared_height": None,
            },
            "final_url": "https://source.example/a.png", "sha256": sha, "raw": "bm90IHJlYWxseSBhIHBpY3R1cmU=",
            "ocr": {
                "image_sha256": sha, "width": 9, "height": 9, "media_type": "image/png",
                "spans": [{"text": w, "confidence": 90.0, "region": region} for w in ("PORT", "NAHA")],
                "engine_revision": "stand-in", "language_pack_sha256": {},
            },
            "config_sha256": "1" * 64,
            "interpretation": {
                "schema": "ghimera.visual-interpretation/1", "image_sha256": sha, "relevant": True,
                "claims": [{"text": "A crane stands at the berth.", "regions": [region]}],
                "model_id": "m", "model_revision": "1", "reviewer_model_id": "r", "reviewer_model_revision": "1",
                "request_sha256": "2" * 64, "response_sha256": "3" * 64,
                "review_request_sha256": "4" * 64, "review_response_sha256": "5" * 64,
            },
            "relevance_reason": "shows the port",
        }
    ]  # fmt: skip
    return Document.model_validate(raw)


async def ordinary(tmp):
    limits = {"max_input_chars": 4000, "dimensions": 8, "max_batch_texts": 4}
    policy = config(
        tmp, 12345, directory="/srv/ghimera/store", chunk_chars=40, overlap_chars=8, minimum_cosine=-1.0,
        encoder=service(12345, **limits), query_encoder=service(12345, text_prefix="query: ", **limits),
        encoding_recovery={"schema": "ghimera.encoding-recovery/1", "max_calls": 100, "max_input_chars": 100000, "max_stored_bytes": 5000000},
    )  # fmt: skip
    write("config.json", json.loads(policy.model_dump_json()))
    local = policy.model_copy(update={"directory": tmp / "store"})
    material = await harvest(*TEXTS)
    write("harvest.json.gz", material.model_dump_json())
    store = open_corpus(local, create=True, passage=Vectors(policy.encoder), query=Vectors(policy.query_encoder))
    receipt = await store.append(material)
    keep(local.directory, "python.sqlite.gz")
    expected = {
        "identity": policy.identity, "recipe_identity": policy.recipe_identity, "corpus_id": store.identity,
        "encoder": json.loads(policy.encoder.model_dump_json()), "added_passages": receipt.added_passages,
        "documents": [hashlib.sha256(d.model_dump_json().encode()).hexdigest() for d in material.documents],
        "invocation": receipt.encoding_recovery[0].invocation_sha256,
        "questions": [],
    }  # fmt: skip
    for text in QUESTIONS:
        answer = await store.search(text, top_k=5, retrieval=hybrid(vector_candidates=20, lexical_candidates=20))
        plain = await store.search(text, top_k=5)
        expected["questions"].append(
            {
                "text": text, "retrieval": json.loads(answer.retrieval.model_dump_json()),
                "hits": [json.loads(h.model_dump_json()) for h in answer.hits],
                "plain": [[h.passage_id, h.cosine] for h in plain.hits],
            }
        )  # fmt: skip
    reading = reader_policy(store, retrieval=hybrid(), max_response_bytes=30000)
    bundle = await CorpusEvidenceReader(reading, store).read("port report")
    leads = binding(store, retrieval=hybrid(), max_response_bytes=30000)
    found = await CorpusLeadSearch(leads, store).request(request())
    session = RetainedResearchSession(
        reuse_policy(CorpusEvidenceReader(reading, store)), CorpusEvidenceReader(reading, store), "What happened at the port?"
    )
    await session.query("port report")
    write("bundle.json.gz", bundle.model_dump_json())
    write("report.json.gz", session.report.model_dump_json())
    write("leads.json.gz", found.raw.decode())
    expected["leads_policy"] = json.loads(leads.model_dump_json())
    expected["reuse_policy"] = json.loads(session.report.policy.model_dump_json())
    expected["leads"] = [[h.url, h.title, h.snippet] for h in found.hits]
    expected["originals"] = [json.loads(o.origin.model_dump_json()) for o in session.report.graph_originals]
    expected["notices"] = [json.loads(n.model_dump_json()) for n in session.report.notices]
    store.close()
    shown = pictured(material.documents[0])
    reviewed = (await reviewed_harvest(tmp)).documents[0]
    write(
        "readings.json.gz",
        json.dumps(
            [
                {"document": json.loads(d.model_dump_json()), "sha256": hashlib.sha256(d.model_dump_json().encode()).hexdigest(),
                 "passages": [p.model_dump_json() for p in document_passages(d, policy)]}
                for d in (shown, reviewed)
            ],
            ensure_ascii=False,
        ),
    )  # fmt: skip
    write("expected.json", expected)

    for name, decided in (("unknown", False), ("decided", True)):
        place = policy.model_copy(update={"directory": tmp / name})
        first = await harvest(("zh", "港口"))
        store = open_corpus(place, create=True, passage=Interrupted(policy.encoder))
        try:
            await store.append(first)
        except RuntimeError:
            pass
        lost = invocation_id(place, "passage", store, ("港口",))
        if decided:
            store.reconcile_encoding(reconciliation(store, lost))
        store.close()
        keep(place.directory, name + ".sqlite.gz")
    write("short-harvest.json.gz", first.model_dump_json())


async def learned(tmp):
    recovery = {"schema": "ghimera.encoding-recovery/1", "max_calls": 50, "max_input_chars": 100000, "max_stored_bytes": 1000000}
    recipe = learned_corpus(tmp, encoding_recovery=recovery)
    port = ScoresPort(recipe.reranking)
    store = native_store(recipe, port, create=True)
    await store.append(await harvest(("en", "ports report"), ("en", "a school report")))
    keep(recipe.directory, "reranked.sqlite.gz")
    cfg = run_config(tmp, store)
    spend, ledger = opened(cfg)
    ask = {"top_k": 2, "retrieval": hybrid()}
    first = await store.search("ports", rerank_invoker=RunBoundReranker(spend, ledger, channel="discovery", decision=decision()), **ask)
    again = await store.search(
        "ports", rerank_invoker=RunBoundReranker(spend, ledger, channel="discovery", decision=decision(original=first.reranking_run.intent_sequence)), **ask
    )
    rows = []
    for row in ledger.snapshot():
        full = json.loads(row.model_dump_json())
        rows.append({k: v for k, v in full.items() if k in ("sequence", "event", "model", "reason") or k.startswith(("model_", "rerank_"))})
    ledger.close()
    store.close()
    write("reranked.json.gz", json.dumps({
        "config": json.loads(recipe.model_dump_json()), "search": json.loads(cfg.search.model_dump_json()), "rows": rows,
        "policy": json.loads(cfg.research.reranking.model_dump_json()),
        "first": json.loads(first.model_dump_json()), "again": json.loads(again.model_dump_json()),
    }, ensure_ascii=False))  # fmt: skip


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    write("words.json", [[text, list(native_tokens(text))] for text in WORDS + tuple(t for _, t in TEXTS)])
    for step in (ordinary, learned):
        tmp = Path(tempfile.mkdtemp())
        try:
            asyncio.run(step(tmp))
        finally:
            shutil.rmtree(tmp)


main()
