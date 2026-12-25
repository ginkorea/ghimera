#!/usr/bin/env python3
"""Expected results for tests/test_graph.cpp, written by the Python core itself.

Usage: graph_fixtures.py CORE OUT.json [FULL.json]

CORE is a checkout of the Python core (its src and tests are imported, never written). Each case runs the
core's own jobs with the model doubles of its tests and keeps the replies the doubles gave and the digests of
everything the core then asked, logged and saved. FULL.json also gets the texts behind the digests.
"""
import asyncio, hashlib, json, os, shutil, sys, time
from pathlib import Path

CORE, OUT, *FULL_OUT = (Path(a).resolve() for a in sys.argv[1:])
sys.dont_write_bytecode = True
sys.path[:0] = [str(CORE / "src"), str(CORE)]
os.chdir(CORE)
WORK = Path("/tmp/ghimera-graph-fixtures")  # part of the recipes, so part of their digests

from ghimera.config import GhimeraConfig
from ghimera.doubles import FakeJudge
from ghimera.graph import MemoryGraphSink, ResearchGraph
from ghimera.graph_planning import build_context, validate_context
from ghimera.graph_types import GraphEvidence
from ghimera.identity_automation import IdentityStage, validate_identity_rows
from ghimera.journal import DirectoryLedgerSink
from ghimera.ledger import Ledger
from ghimera.model_client import INSTRUCTIONS, SelfHostedModel
from ghimera.models import Goal, LedgerRow
from ghimera.refusals import GhimeraRefused
from ghimera.research_types import PlanningRequest, Question, ResearchPlan, SearchQuery
from ghimera.semantic_graph import SemanticStage, validate_rows
from ghimera.semantic_scoring import EmbeddingScorer
from ghimera.embedding import SelfHostedEncoder
from ghimera.spend import RunSpend
from ghimera.visual_evidence import graph_visual_readings, project_visuals
from tests import (test_compact_semantic_quotes as compact, test_graph_bound_semantics as bound, test_graph_planning as planning,
                   test_identity_automation as automation, test_identity_planning as naming, test_identity_selection as choosing,
                   test_pdf_transcription_graph as pdf, test_research_graph as research, test_reviewed_graph_bound_semantics as reviewed_bound,
                   test_semantic_batching as batching, test_semantic_factorization as factors, test_semantic_graph as semantic,
                   test_semantic_grounding as grounding, test_semantic_quote_selection as quotes, test_semantic_recovery as recovery,
                   test_semantic_review_dimensions as dimensions, test_semantic_selection as selection, test_semantic_verification as review,
                   test_visual_evidence_graph as visual)

sha = lambda data: hashlib.sha256(data if isinstance(data, bytes) else data.encode()).hexdigest()
CASES, FULL = {}, {}


class Recorder:
    def __init__(self, inner, role, calls):
        self.inner, self.role, self.calls, self.config = inner, role, calls, inner.config

    async def post(self, body):
        response = await self.inner.post(body)
        self.calls.append((self.role, body, response))
        return response


def recipe(cfg):
    raw = json.loads(cfg.model_dump_json())
    out = {k: raw[k] for k in ("graph", "semantics", "models", "identity_automation", "model_work", "journal") if raw.get(k)}
    if raw.get("research"):
        out["research"] = {k: raw["research"][k] for k in ("graph_context", "max_model_input_chars") if raw["research"].get(k)}
    if raw.get("scoring"):
        out["scoring"] = {"reference_source": raw["scoring"].get("reference_source")}
    return out


def edited(cfg, change):
    raw = cfg.model_dump(mode="json", by_alias=True)
    change(raw)
    return GhimeraConfig.model_validate(raw)


def with_view(cfg, **limits):
    def change(raw):
        raw["research"] = json.loads(planning.planning_config(WORK).research.model_dump_json())
        raw["research"]["graph_context"].update(schema="ghimera.graph-planning/2", max_gaps=4, **limits)
        raw["research"]["max_model_input_chars"] = 100000
    return edited(cfg, change)


def case(name, cfg, docs, wires, *, steps=None, question="map the organization", run_id="fixture", score=False, views=(), manual=None):
    shutil.rmtree(WORK, ignore_errors=True)
    calls, spend, goal = [], RunSpend(cfg, time.monotonic), Goal(text=question)
    ledger = Ledger(sink=DirectoryLedgerSink(cfg, run_id, goal, FakeJudge().model) if cfg.journal else None)
    client = lambda role: SelfHostedModel(cfg, getattr(cfg.models, role), http=Recorder(wires[role], role, calls))
    checker = cfg.semantics.verification
    extractor = client(cfg.semantics.model_role)
    stage = SemanticStage(cfg, extractor, reviewer=client(checker.model_role) if checker else None)
    if cfg.identity_automation:
        namer = {r: SelfHostedModel(cfg, getattr(cfg.models, r), http=Recorder(wires["identity_" + r], r, calls)) for r in ("analyst", "reviewer")}
        identity = IdentityStage(cfg, namer["analyst"], namer["reviewer"])
    sink, prior, refused, decided = MemoryGraphSink(), [], None, []

    async def run():
        nonlocal refused
        graph = ResearchGraph(cfg.graph, run_id, sink, **(dict(identity_config=cfg, identity_ledger=ledger) if cfg.identity_automation else {}))
        await graph.start(question)
        try:
            for step in steps or [f"page {i}" for i in range(len(docs))]:
                if step == "identity":
                    await identity.run(question, graph, spend, ledger)
                elif step == "retract":
                    known = graph.snapshot().identity_decisions
                    decision = await graph.decide_identity(operation="retract", members=(), retracts=(known[0].id,), evidence=known[0].evidence, authority="owner", revision="1", reason="Not the same office.")
                    decided.append(json.loads(decision.model_dump_json()))
                else:
                    doc = docs[int(step.split()[1])]
                    identity_ = await graph.document(doc.url, doc.raw, doc.extracted.text, "extractor@1")
                    if score:
                        ledger.append(LedgerRow(sequence=ledger.next_sequence, event="extraction", url=doc.url, extraction=doc.extracted.extraction, reason="controlled_native_parser"))
                        encoder = SelfHostedEncoder(cfg.scoring.encoder, http=selection.EncodingWire(cfg.scoring.encoder))
                        await EmbeddingScorer(cfg.scoring, encoder).rank(goal, doc.extracted, spend, ledger)
                        prior.extend(json.loads(r.model_dump_json()) for r in ledger.snapshot())
                    await stage.extract(question, doc, identity_, graph, spend, ledger)
        except GhimeraRefused as exc:
            refused = exc.code.value
        return graph

    graph = asyncio.run(run())
    rows = ledger.snapshot()
    ledger.close()
    validate_rows(cfg, rows)
    evidence = {}
    for row in rows:
        for call in (row.model_call,):
            if call is not None:
                evidence[call.request_sha256] = call
    out = dict(recipe=recipe(cfg), question=question, run_id=run_id, refused=refused, steps=steps or [f"page {i}" for i in range(len(docs))], decided=decided, prior=prior,
               pages=[dict(url=d.url, sha256=d.sha256, text=d.extracted.text, title=d.extracted.title, language=d.extracted.language,
                           **(dict(record=json.loads(d.model_dump_json())) if cfg.model_work else {})) for d in docs])
    full = dict(asked=[], rows=[r.model_dump_json() for r in rows], batches=[b.canonical_bytes().decode() for b in sink._batches])
    out["calls"] = []
    for role, body, response in calls:
        request = json.loads(body)
        system, user = (m["content"] for m in request["messages"])
        full["asked"].append([system, user])
        call = evidence.get(sha(body))
        content = json.loads(response.body)["choices"][0]["message"]["content"] if response.status == 200 else ""
        out["calls"].append(dict(role=role, system=sha(system), user=sha(user), reply=content, evidence=json.loads(
            call.model_dump_json(include={"request_sha256", "response_sha256", "response_bytes", "status", "latency_seconds", "usage", "completion"})) if call else None))
    # A sentence of its own says why a step was refused; everything else is the same byte for byte.
    out["rows"] = [sha(r.model_copy(update={"detail": None}).model_dump_json()) for r in rows]
    out["batches"] = [b.content_digest() for b in sink._batches]
    out["views"] = []
    full["views"] = []
    if cfg.research is not None and cfg.research.graph_context is not None:
        rows = tuple(r.model_copy(update={"detail": "as said"}) if r.detail else r for r in rows)  # a failed passage's gap is named by its whole row
        for change in ({}, *views):
            def update(raw):
                context = raw["research"]["graph_context"]
                context.update({k: v for k, v in change.items() if k != "identity"})
                if "identity" in change:
                    context["identity"].update(change["identity"])
                raw["models"]["planner"].update(max_input_chars=10**6, max_request_bytes=10**7)
                raw["research"]["max_model_input_chars"] = 10**6
            other = edited(cfg, update)
            view = build_context(other, rows)
            try:
                validate_context(other, view, tuple(docs))
            except GhimeraRefused:
                out["views"].append(dict(policy=json.loads(other.research.graph_context.model_dump_json()), view=view.content_digest(), references=len(view.references), instructions=None))
                full["views"].append(view.model_dump_json())
                continue
            captured = []

            class Stop(Exception): ...

            class Plan:
                config = other.models.planner

                async def post(self, body):
                    captured.append(json.loads(body)["messages"])
                    raise Stop

            request = PlanningRequest(intent=question, questions=(), documents=tuple(docs), assessment=None, max_questions=3, max_queries=3, max_query_chars=200, graph_context=view)
            try:
                asyncio.run(SelfHostedModel(other, other.models.planner, http=Plan()).plan(request))
            except Stop:
                pass
            system = captured[0][0]["content"].split("\nOutput schema: ")[0]
            said = system[system.index(INSTRUCTIONS["plan"]) + len(INSTRUCTIONS["plan"]):]
            out["views"].append(dict(policy=json.loads(other.research.graph_context.model_dump_json()), view=view.content_digest(), references=len(view.references), instructions=sha(said)))
            full["views"].append(view.model_dump_json())
    CASES[name], FULL[name] = out, full


def main():
    text = semantic.document().extracted.text
    two = (semantic.document(), semantic.document(url="https://example.org/independent"))
    plain = semantic.configured(WORK)
    SW = semantic.SemanticWire
    case("extract_v1", plain, two, dict(analyst=SW(plain.models.analyst)))
    cfg = semantic.configured(WORK, schema="ghimera.semantics/2", prompt_profile="explicit_mention_keys")
    case("extract_v2", cfg, two[:1], dict(analyst=SW(cfg.models.analyst, confidence=0.4)))
    cfg = semantic.configured(WORK, schema="ghimera.semantics/3", prompt_profile="native_span_keys", window_chars=8, max_windows_per_document=1)
    case("extract_v3_cut", cfg, two[:1], dict(analyst=SW(cfg.models.analyst, wrong_surface=True)))
    cfg = bound.graph_bound_config(WORK)
    case("extract_v5", cfg, two, dict(analyst=SW(cfg.models.analyst)))
    cfg = bound.retained_config(WORK)
    case("extract_v5_logged", cfg, two[:1], dict(analyst=SW(cfg.models.analyst)))

    cfg = with_view(review.reviewed_config(WORK))
    case("review_v1", cfg, two[:1], dict(analyst=SW(cfg.models.analyst), reviewer=review.ReviewWire(cfg.models.reviewer, rejected="m2", coverage="incomplete")))
    cfg = factors.factorized_config(WORK)
    case("review_v2", cfg, two[:1], dict(analyst=SW(cfg.models.analyst), reviewer=factors.FactorizedWire(cfg.models.reviewer, dimension="direction", verdict="ambiguous")))
    cfg = with_view(grounding.grounded_config(WORK))
    more = semantic.document(text + "\n丙委員會隸屬乙委員會。")
    case("review_v3", cfg, (more,), dict(analyst=SW(cfg.models.analyst), reviewer=grounding.GroundedWire(cfg.models.reviewer, findings=(grounding.missing_mention(more), grounding.missing_relation(more)))))
    cfg = with_view(batching.batching_config(WORK))
    case("review_v4", cfg, (more,), dict(analyst=SW(cfg.models.analyst), reviewer=batching.BatchWire(cfg.models.reviewer, findings=(grounding.missing_mention(more),))))
    cfg = batching.batching_config(WORK)
    case("review_v4_refused", cfg, two[:1], dict(analyst=SW(cfg.models.analyst), reviewer=batching.BatchWire(cfg.models.reviewer, defect="invented")))
    case("review_v4_down", cfg, two[:1], dict(analyst=SW(cfg.models.analyst), reviewer=batching.BatchWire(cfg.models.reviewer, fail_at=2)))
    for profile in ("assigned_role_checks", "proposal_date_checks"):
        cfg = edited(batching.batching_config(WORK), lambda raw: raw["semantics"]["verification"].update(prompt_profile=profile))
        case("review_" + profile, cfg, two[:1], dict(analyst=grounding.DatedWire(cfg.models.analyst), reviewer=Dated(cfg.models.reviewer)))
    cfg = dimensions.dimension_config(WORK)
    case("review_independent", cfg, (more,), dict(analyst=SW(cfg.models.analyst), reviewer=dimensions.DimensionWire(cfg.models.reviewer, findings=(grounding.missing_mention(more),))))
    cfg = with_view(quotes.quote_config(WORK))
    case("review_quotes", cfg, (quotes.native_document(),), dict(analyst=SW(cfg.models.analyst), reviewer=quotes.QuoteWire(cfg.models.reviewer)))
    cfg = compact.compact_config(WORK)
    case("review_compact", cfg, (quotes.native_document(),), dict(analyst=SW(cfg.models.analyst), reviewer=quotes.QuoteWire(cfg.models.reviewer)))
    case("review_compact_unknown_quote", cfg, (quotes.native_document(),), dict(analyst=SW(cfg.models.analyst), reviewer=quotes.QuoteWire(cfg.models.reviewer, defect="unknown")))
    cfg = reviewed_bound.partitioned_config(WORK, quotes=True, durable=True)
    case("review_v6_logged", cfg, (quotes.native_document(),), dict(analyst=SW(cfg.models.analyst), reviewer=quotes.QuoteWire(cfg.models.reviewer)))

    cfg = recovery.recovery_config(WORK, research=True, window_chars=len(text))
    case("recovery", cfg, (semantic.document(text=text * 2),), dict(analyst=SW(cfg.models.analyst), reviewer=recovery.FirstReviewFails(cfg.models.reviewer)))
    cfg = recovery.recovery_config(WORK, limit=1, window_chars=len(text))
    case("recovery_spent", cfg, (semantic.document(text=text * 2),), dict(analyst=SW(cfg.models.analyst), reviewer=review.ReviewWire(cfg.models.reviewer, defect="digest")))

    cfg = edited(selection.selection_config(WORK, research=True), lambda raw: raw["scoring"].update(max_windows=60))
    case("closest", cfg, (selection.native_document(cfg),), dict(analyst=SW(cfg.models.analyst)), question=selection.GOAL, run_id="selected", score=True)
    case("closest_refused", cfg, (selection.native_document(cfg),), dict(analyst=SW(cfg.models.analyst, wrong_surface=True)), question=selection.GOAL, run_id="selected", score=True)

    three = (semantic.document(), semantic.document(url="https://example.org/two"), semantic.document("甲委員會隸屬丙委員會。", url="https://example.org/three"))
    cfg = planning.planning_config(WORK, max_context_chars=30000)
    case("view_v1", cfg, two, dict(analyst=SW(cfg.models.analyst)), views=(dict(max_context_chars=6000), dict(max_entities=3), dict(max_evidence_chars=20), dict(max_relations=1)))
    cfg = naming.identity_config(WORK)
    case("view_disputes", cfg, three, dict(analyst=naming.DatedWire(cfg.models.analyst, [("2025-01-01", "2025-12-31"), (None, None), ("2025-06-01", "2026-01-01")])),
         views=(dict(identity=dict(max_pair_checks=1)), dict(identity=dict(max_disputes=1)), dict(identity=dict(unknown_time_policy="skip")), dict(identity=dict(max_groups=1)), dict(identity=dict(max_members_per_group=2)),
                dict(selection="identity_first"), dict(selection="identity_first", max_entities=3), dict(selection="identity_first", max_context_chars=9000)))
    for cross in (False, True):
        cfg = naming.alias_config(WORK, cross_role=cross)
        case("view_alias" + "_across_roles" * cross, cfg, (semantic.document("甲委員會又稱乙委員會。"),), dict(analyst=naming.AliasWire(cfg.models.analyst, cross_role=cross)), views=(dict(selection="identity_first"),))

    pages = {"https://example.org/a": "海事局 is also known as Maritime Bureau.", "https://example.org/b": "Maritime Bureau is the English name of 海事局 since 2020-01-01.",
             "https://example.org/c": "The Maritime Bureau moved."}
    docs = tuple(semantic.document(t, url=u) for u, t in pages.items())
    names = (("entity", "海事局"), ("entity", "Maritime Bureau"))
    def identity_case(name, steps, verdict="supported", operation="merge", dates=(None, None), drift=False, **limits):
        def roomy(raw):
            raw["research"].update(max_model_input_chars=300000)
            raw["research"]["graph_context"].update(max_context_chars=300000, max_evidence_chars=100000)
            for role in ("planner", "analyst", "reviewer", "judge"):
                raw["models"][role].update(max_input_chars=300000, max_request_bytes=1000000)
        cfg = edited(automation.configured(WORK, max_context_chars=300000, **limits), roomy)
        A, R = cfg.models.analyst, cfg.models.reviewer
        case(name, cfg, docs, dict(analyst=automation.MentionWire(A, names), identity_analyst=automation.IdentityWire(A, operation=operation, dates=dates, drift=drift),
                                   identity_reviewer=automation.IdentityWire(R, verdict=verdict)), steps=steps, question="map aliases", run_id="identity-1", views=(dict(max_entities=2),))
    identity_case("identity_merge", ["page 0", "page 1", "identity", "retract", "page 2", "identity"])
    identity_case("identity_ambiguous", ["page 0", "page 1", "identity"], verdict="ambiguous")
    identity_case("identity_few_pairs", ["page 0", "page 1", "identity", "identity"], max_pairs_per_pass=1, max_mentions=2)
    identity_case("identity_drift", ["page 0", "page 1", "identity"], drift=True)
    identity_case("identity_invented_date", ["page 0", "identity"], dates=("2019-01-01", None))

    files()
    toml()
    json.dump(CASES, open(OUT, "w"), ensure_ascii=False, separators=(",", ":"))
    if FULL_OUT:
        json.dump(FULL, open(FULL_OUT[0], "w"), ensure_ascii=False)
    shutil.rmtree(WORK, ignore_errors=True)


class Dated(batching.BatchWire):
    """Says about dates what the proposal says."""

    async def post(self, body):
        packet = json.loads(json.loads(body)["messages"][1]["content"])
        self.date_asserted = any("valid_from" in r for r in packet["semantic_proposal"]["relations"])
        return await super().post(body)


def toml():
    """The digests of graph_recipe.toml's sections, as the core reads them."""
    import tomllib
    from ghimera.graph_planning_types import GraphPlanningConfig
    from ghimera.graph_types import GraphConfig
    from ghimera.identity_automation_types import IdentityAutomationConfig
    from ghimera.semantic_types import SemanticConfig
    raw = tomllib.loads((Path(__file__).resolve().parent.parent / "tests/fixtures/graph_recipe.toml").read_text())
    CASES["toml"] = dict(graph=GraphConfig.model_validate(raw["graph"]).content_digest(), semantics=SemanticConfig.model_validate(raw["semantics"]).content_digest(),
                         planning=GraphPlanningConfig.model_validate(raw["research"]["graph_context"]).content_digest(), identity_automation=IdentityAutomationConfig.model_validate(raw["identity_automation"]).content_digest())


def files():
    """Graphs written step by step: a plan, a page, a scanned PDF, pictures, and a person's decisions."""
    from ghimera.graph_types import GraphPdfReading, GraphReadingPage, IdentityResolutionConfig
    raw = json.loads(visual.graph_policy(WORK).model_dump_json())
    raw["roles"] += [dict(name="question", kind="research_question"), dict(name="query", kind="search_query")]
    raw["relations"] += [dict(name="question_for", predicate="question_for", source_roles=["question"], target_roles=["intent"], semantic=False),
                         dict(name="query_for", predicate="query_for", source_roles=["query"], target_roles=["question"], semantic=False)]
    raw["relations"][0]["target_roles"].append("query")
    raw["identity_resolution"] = dict(schema="ghimera.identity-resolution/1", roles=["entity"], max_decisions=20, max_members_per_decision=5, max_evidence_per_decision=5, max_reason_chars=1000)
    from ghimera.graph_types import GraphConfig
    cfg, sink = GraphConfig.model_validate(raw), MemoryGraphSink()
    picture = visual.image_document()
    plan = ResearchPlan(questions=(Question(id="q1", text="Who runs the ports?"),), queries=(SearchQuery(text="ports bureau", question_ids=("q1",)), SearchQuery(text="海事局", question_ids=("q1",), language="zh")))
    scan = "甲部門\n\n乙部門"
    reading = GraphPdfReading(schema="ghimera.graph-pdf-reading/1", source_sha256=sha(b"scan"), text_sha256=sha(scan), config_sha256="1" * 64, pages=tuple(
        GraphReadingPage(page_index=i, start=s, end=e, text_sha256=sha(t), image_sha256="2" * 64, transcription_call_sha256="3" * 64, review_call_sha256="4" * 64) for i, s, e, t in ((0, 0, 3, "甲部門"), (1, 5, 8, "乙部門"))))
    text, decisions, views = "海事局 is also named Maritime Bureau (M. Bureau). This name changed in 2020.", [], []

    async def run():
        graph = ResearchGraph(cfg, "files-1", sink)
        await graph.start("ports")
        parents = [graph.node("question", f"{graph.intent_id}:{q.id}:{q.text}", q.text, "plan@1") for q in plan.questions]
        await graph.append(nodes=tuple(parents), edges=tuple(graph.edge("question_for", n.id, graph.intent_id, "plan@1") for n in parents))
        searches = []
        for query in plan.queries:
            node = graph.node("query", graph.intent_id + ":" + query.content_digest(), query.text, "plan@1")
            await graph.append(nodes=(node,), edges=(graph.edge("query_for", node.id, parents[0].id, "plan@1"),))
            searches.append(node.id)
        await graph.discovered("https://example.org/source", searches[1])
        page = await graph.document("https://example.org/source", text.encode(), text, "native@1")
        evidence = GraphEvidence.from_reading(page, sha(text), text, 0, len(text))
        names = tuple(graph.node("entity", f"{page}:{i}", label, "source-mention@1") for i, label in enumerate(("海事局", "Maritime Bureau", "M. Bureau")))
        await graph.append(nodes=names, edges=tuple(graph.edge("mentions", page, n.id, "native@1", evidence=(evidence,), confidence=0.9) for n in names))
        paper = await graph.document("https://example.org/scan.pdf", b"scan", scan, "transcription@1", pdf_reading=reading)
        office = graph.node("entity", f"{paper}:5:8", "乙部門", "source-mention@1")
        await graph.append(nodes=(office,), edges=(graph.edge("mentions", paper, office.id, "transcription@1", evidence=(GraphEvidence.from_reading(paper, sha(b"scan"), scan, 5, 8, pdf_reading=reading),), confidence=0.95),))
        shown = await graph.document(picture.url, picture.raw, picture.extracted.text, "native@1", visual_readings=graph_visual_readings(picture.images))
        await project_visuals(graph, shown, cfg.visual_projection)

        async def decide(operation, members=(), retracts=(), **dates):
            from datetime import date
            made = await graph.decide_identity(operation=operation, members=tuple(members), retracts=tuple(retracts), evidence=(evidence,), authority="owner", revision="review@1",
                                               reason="The page names them together.", **{k: date.fromisoformat(v) for k, v in dates.items()})
            decisions.append(json.loads(made.model_dump_json()))
            return made
        merge = await decide("merge", (names[1].id, names[0].id), valid_from="2020-01-01", valid_to="2025-12-31")
        split = await decide("split", (names[0].id, names[1].id), retracts=(merge.id,))
        await decide("merge", (names[0].id, names[1].id, names[2].id), retracts=(split.id,), valid_from="2020-01-01")
        from datetime import date
        for day in (None, "2019-12-31", "2020-01-01"):
            views.append([day, graph.identity_view(as_of=date.fromisoformat(day) if day else None).content_digest()])
        return graph.snapshot().content_digest()

    snapshot = asyncio.run(run())
    page = json.loads(picture.model_dump_json())
    CASES["files"] = dict(graph=raw, plan=json.loads(plan.model_dump_json()), text=text, scan=dict(text=scan, reading=json.loads(reading.model_dump_json()), sha256=sha(b"scan")),
                          picture=dict(url=page["url"], sha256=page["sha256"], text=page["extracted"]["text"], images=page["images"]), decisions=decisions, views=views, snapshot=snapshot,
                          batches=[b.canonical_bytes().decode() for b in sink._batches])


main()
