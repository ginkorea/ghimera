"""The records of a run, read and continued by both versions.

usage: test_records_python.py GHIMERA_NATIVE GHN_TESTS   checks each against the other
       test_records_python.py --write FILE               writes the samples that test_records.cpp compares with
Needs the Python package with its test extras. Without them it says so and passes.
"""

import asyncio
import gzip
import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "src"), str(ROOT)]
os.chdir(ROOT)
try:
    import pytest  # noqa: F401
    from pydantic import BaseModel

    from ghimera.doubles import FakeJudge
    from ghimera.journal import DirectoryLedgerSink, read_journal
    from ghimera.journal_types import canonical
    from ghimera.model_reconciliation import unreconciled_model_sequences, validate_decisions
    from ghimera.models import Goal, LedgerRow
    from ghimera.run_encoding import validate_run_encoding_rows
    from ghimera.run_encoding_types import RunEncodingScope
    from ghimera.semantic_scoring import selected_windows
    from ghimera.source_work import SourceWorkStore, read_source_work
except ImportError as missing:
    print(f"skipped: {missing}")
    raise SystemExit(0) from None


def json_of(record: BaseModel) -> str:
    return record.model_dump_json()


def journal(root: Path) -> dict:
    return dict(
        schema="chimera.run-journal-config/1",
        directory=str(root / "runs"),
        max_record_bytes=2000000,
        max_journal_bytes=10000000,
        max_summary_bytes=2000000,
        max_records=2000,
    )


def source_policy(**more: object) -> dict:
    return dict(
        dict(
            schema="ghimera.source-work/1",
            max_operations=20,
            max_page_bytes=100000,
            max_result_bytes=200000,
            max_operation_bytes=310000,
            max_store_bytes=10000000,
            database_timeout_seconds=2,
        ),
        **more,
    )


def collected(root: Path):
    from tests.test_c0 import scope
    from tests.test_source_work import collector, configured

    cfg = configured(root)
    result = asyncio.run(
        collector(cfg).run(
            Goal(text="ports 港口", seeds=("https://example.org/one",)),
            scope(max_depth=1),
            run_id="collected",
        )
    )
    return cfg, result


def scored(root: Path, mode: str):
    from tests.test_run_encoding import launch, prepared

    cfg, _, doc = prepared(root)
    (root / "config.json").write_text(json_of(cfg))
    (root / "document.json").write_text(json_of(doc))
    launch(root, mode)
    return cfg, doc


def library(root: Path):
    from tests.test_encoding_reconciliation import unknown_append
    from tests.test_encoding_recovery import recovery_policy

    policy = recovery_policy(root)
    store, material, unknown = asyncio.run(unknown_append(policy))
    return policy, store, material, unknown


def samples() -> list[dict]:
    from tests.test_encoding_reconciliation import decision

    found: list[BaseModel] = []
    with tempfile.TemporaryDirectory() as name:
        root = Path(name)
        cfg, _ = collected(root / "a")
        report = read_journal(cfg.journal, "collected")
        found += [*report.rows, report.summary.documents[0], report.header.goal, cfg.journal]
        found += [cfg.source_work, *read_source_work(cfg, "collected").operations[:1]]
        (root / "b").mkdir()
        cfg, _ = scored(root / "b", "source_ack")
        found += read_journal(cfg.journal, "run").rows
        found += [cfg.scoring]
        (root / "c").mkdir()
        policy, store, _, unknown = library(root / "c")
        chosen = decision(store, unknown)
        found += [policy, chosen, store.reconcile_encoding(chosen)]
        store.close()
    found.append(refused_call())
    out, seen = [], set()
    for record in found:
        text = json_of(record)
        if text in seen:
            continue
        seen.add(text)
        out.append(
            dict(
                shape=type(record).__name__,
                text=text,
                canonical_sha256=hashlib.sha256(canonical(record)).hexdigest(),
            )
        )
    return out


def refused_call():
    from ghimera.model_types import ModelCallEvidence
    from tests.test_served_models import service

    digest = "1" * 64
    return ModelCallEvidence(
        schema="chimera.model-call/1",
        service=service(9),
        task="plan",
        prompt_revision="p/1",
        request_sha256=digest,
        response_sha256=digest,
        response_bytes=20,
        status=200,
        latency_seconds=3e-05,
        usage=dict(prompt_tokens=1, completion_tokens=2, total_tokens=3),
        input_chars=4,
        context_sha256=digest,
        selected_spans=(("a", 0, 3),),
        omitted_document_ids=(),
        omitted_chars=0,
        outcome="refused",
        completion=dict(
            schema="ghimera.completion-shape/1",
            choices=1,
            model_matches=True,
            finish_reason="length",
            final_content="present",
            refusal_present=False,
            reasoning_present=False,
        ),
    )


if sys.argv[1] == "--write":
    Path(sys.argv[2]).write_text(json.dumps(samples(), ensure_ascii=False, indent=0) + "\n")
    raise SystemExit(0)


native, tests = (str(Path(argument).resolve()) for argument in sys.argv[1:3])


def ask(*arguments: str) -> tuple[int, str]:
    done = subprocess.run([native, *arguments], capture_output=True, text=True, timeout=30)
    assert done.returncode != 2, done.stderr
    return done.returncode, done.stdout


def recipe(root: Path, cfg) -> str:
    from tests.test_collector_command import toml_lines

    tables = cfg.model_dump(mode="json", by_alias=True)
    kept = {k: tables[k] for k in ("journal", "source_work", "model_work", "research_recovery") if tables.get(k)}
    path = root / "records.toml"
    path.write_text("\n".join(toml_lines(kept)))
    return str(path)


def continued(runs: Path) -> None:
    done = subprocess.run(
        [tests, "logs_begun_in_python_are_continued"],
        env=dict(os.environ, GHN_PYTHON_RUNS=str(runs)),
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert done.returncode == 0, done.stderr


def python_runs_are_read(root: Path) -> None:
    cfg, _ = collected(root)
    where = recipe(root, cfg)
    code, said = ask("run-log", "--records", where, "--run-id", "collected")
    rows = len(read_journal(cfg.journal, "collected").rows)
    assert (code, said.split()[:3]) == (0, ["run_id=collected", "state=complete", f"rows={rows}"])
    _, said = ask("originals", "--records", where, "--run-id", "collected")
    operations = len(read_source_work(cfg, "collected").operations)
    assert said == f"run_id=collected operations={operations} writer_active=False unresolved=0\n"


def model_calls_and_pages_are_continued(root: Path) -> None:
    from tests.test_c0 import config
    from tests.test_intent_research import policy as research

    recovery = dict(
        schema="ghimera.research-recovery/3",
        max_snapshot_bytes=1000000,
        clock_policy="include_downtime",
        tail_policy="acknowledged_model_return",
        model_reconciliation=dict(
            schema="ghimera.model-reconciliation-policy/1", max_decisions_per_run=2, max_decision_bytes=16384
        ),
    )
    frontier = dict(schema="ghimera.source-frontier/1", max_entries=5, max_entry_bytes=9000, max_frontier_bytes=90000)
    cfg = config(
        journal=journal(root),
        source_work=source_policy(frontier=frontier),
        model_work=dict(
            schema="ghimera.model-work/1",
            uncertain_policy="hold",
            results=dict(schema="ghimera.model-results/1", max_result_bytes=100000),
        ),
        research=research(),
        research_recovery=recovery,
    )
    sink = DirectoryLedgerSink(cfg, "both", Goal(text="ports 港口"), FakeJudge().model)
    sink.append(LedgerRow(sequence=0, event="policy", reason="begun in Python", latency_seconds=1.5e-07))
    sink.close()
    continued(root / "runs")
    report = read_journal(cfg.journal, "both")
    events = [row.event for row in report.rows]
    assert events == ["policy", *["model_intent", "model_ack"] * 2, "model_intent", "model_replay", "model_attempt", "model_ack"], events
    assert len(validate_decisions(report.rows)) == 1 and not unreconciled_model_sequences(report.rows)
    work = read_source_work(cfg, "both")
    assert [item.state for item in work.operations] == ["processed"] and len(work.queued) == 1
    assert work.operations[0].page.body == b"\xff\xfe\0 bytes"
    DirectoryLedgerSink(cfg, "both", Goal(text="ports 港口"), FakeJudge().model, resume_rows=report.rows).close()
    SourceWorkStore.resume(cfg, "both", len(report.rows)).close()


def searches_are_continued(root: Path) -> None:
    from ghimera.query_work import validate_query_rows
    from ghimera.research_types import SearchResponse
    from tests.test_c0 import config
    from tests.test_intent_research import policy as research

    cfg = config(
        journal=journal(root),
        source_work=source_policy(
            frontier=dict(
                schema="ghimera.source-frontier/1", max_entries=5, max_entry_bytes=9000, max_frontier_bytes=90000
            )
        ),
        model_work=dict(
            schema="ghimera.model-work/1",
            uncertain_policy="hold",
            results=dict(schema="ghimera.model-results/1", max_result_bytes=100000),
        ),
        research=dict(research(), search_concurrency=1),
        research_recovery=dict(
            schema="ghimera.research-recovery/4",
            max_snapshot_bytes=1000000,
            clock_policy="include_downtime",
            tail_policy="acknowledged_model_return",
            query_control="serial_acknowledged",
        ),
    )
    DirectoryLedgerSink(cfg, "searched", Goal(text="ports"), FakeJudge().model).close()
    continued(root / "runs")
    rows = read_journal(cfg.journal, "searched").rows
    kept = [row for row in rows if row.query_ack is not None]
    assert [row.query_ack.outcome for row in kept] == ["returned", "refused", "refused"]
    answer = SearchResponse.model_validate_json(kept[0].query_ack.result_json)
    assert answer.hits[0].title == "港口" and answer.raw.startswith(b'{"results"')
    assert validate_query_rows(cfg, rows) == ()


def encoding_calls_are_continued(root: Path) -> None:
    from tests.test_run_encoding import prepared

    cfg, goal, doc = prepared(root)
    feed = doc.source_feed
    sink = DirectoryLedgerSink(cfg, "scored", goal, FakeJudge().model)
    from ghimera.judgment_context import native_scoring_reading
    from ghimera.judgment_types import ScoringSourceBinding

    rows = [LedgerRow(sequence=0, event="extraction", url=feed.source_url, reason="source-feed-parser/1", source_feed=feed)]
    reading = native_scoring_reading(tuple(rows), doc)
    rows.append(LedgerRow(sequence=1, event="scoring_source", url=reading.source_url, reason="native", scoring_reading=reading))
    for row in rows:
        sink.append(row)
    sink.close()
    windows = selected_windows(doc.text, goal, cfg.scoring)
    scope = RunEncodingScope(
        goal_text=goal.text,
        document_sha256=reading.source_sha256,
        canonical_url=reading.source_url,
        source=ScoringSourceBinding(
            schema="ghimera.scoring-source/1",
            source_url=reading.source_url,
            source_sha256=reading.source_sha256,
            text_sha256=reading.text_sha256,
            reading_sequence=1,
            reading_sha256=hashlib.sha256(json_of(rows[1]).encode()).hexdigest(),
        ),
        windows=windows,
        link_inputs=("https://example.org/next\nports",),
    )
    (root / "scope.json").write_text(json_of(scope))
    texts = [doc.text[a:b] for a, b in windows] + list(scope.link_inputs)
    (root / "texts.json").write_text(json.dumps(texts))
    continued(root / "journal")
    report = read_journal(cfg.journal, "scored")
    events = [row.event for row in report.rows][2:]
    assert events == ["run_encoding_intent", "encoding"] * 2 + ["run_encoding_replay"], events
    assert validate_run_encoding_rows(cfg, report.rows, header=report.header)[0] == 2


def a_librarys_decision_is_accepted(root: Path) -> None:
    from tests.test_collector_command import toml_lines
    from tests.test_encoding_recovery import FixtureHttp, open_corpus

    policy, store, material, unknown = library(root)
    seen = store.observe_encoding_invocation(unknown)
    store.close()
    path = root / "library.toml"
    path.write_text("\n".join(toml_lines(policy.model_dump(mode="json", by_alias=True))))
    _, said = ask("store", "lost", str(path))
    assert [call["call"] for call in json.loads(said)] == [unknown]
    ask("store", "decide", str(path), unknown, "--by", "owner", "--reason", "the server has no such request")
    wire = FixtureHttp(policy.encoder)
    store = open_corpus(policy, passage=wire)
    (decided,) = store.encoding_reconciliation_history()
    assert decided.observed == seen
    allowed = store.reconcile_encoding(decided)
    receipt = asyncio.run(store.append(material, encoding_authorizations=(allowed,)))
    assert wire.calls == 1 and receipt.generation == 1
    store.close()


def native_research_is_read(root: Path) -> None:
    """A paused run's saved places, and a finished run held against its log and pages, as the Python core does it."""
    from ghimera.config import GhimeraConfig
    from ghimera.continuation import CheckpointStore
    from ghimera.research_recovery_types import (
        ResearchControlSnapshot,
        ResearchQueryControlSnapshot,
    )
    from ghimera.research_types import ResearchRequest
    from ghimera.result_archive import ArchiveReservation, ResearchResultArchive

    done = subprocess.run([tests, "native_research_runs_are_left"], env=dict(os.environ, GHN_RESEARCH_RUNS=str(root)), capture_output=True, text=True, timeout=60)
    assert done.returncode == 0, done.stdout + done.stderr
    for name in ("paused", "finished"):
        folder = root / name
        config = GhimeraConfig.model_validate_json((folder / "recipe.json").read_text())
        request = ResearchRequest.model_validate_json((folder / "question.json").read_text())
        report = read_journal(config.journal, "r1")
        assert report.state == ("complete" if name == "finished" else "unsealed")
        saved = (folder / "runs" / "r1" / "checkpoint.json").read_bytes()
        kept = CheckpointStore(config, "r1").read(hashlib.sha256(saved).hexdigest())
        assert kept.request == request and kept.model_dump_json().encode() == saved
        place = (folder / "runs" / "r1" / "research-control.json").read_bytes()
        shape = ResearchQueryControlSnapshot if json.loads(place)["schema"].endswith("/2") else ResearchControlSnapshot
        assert canonical(shape.model_validate_json(place)) == place
        if name == "paused":
            continue
        reservation = ArchiveReservation(
            schema="ghimera.command-output/1", run_id="r1",
            config_sha256=hashlib.sha256(config.model_dump_json().encode()).hexdigest(), request_sha256=request.content_digest())
        receipt, result = asyncio.run(ResearchResultArchive.acknowledged_research(
            folder / "out", reservation=reservation, config=config, request=request, max_bytes=50000000, max_reservation_bytes=10000))
        assert result.status == "answered" and receipt.documents == 3
        journal_dir = folder / "runs" / "r1"
        for path in [*(journal_dir / f for f in ("header.json", "ledger.jsonl", "summary.json",
                                                  "checkpoint.json", "research-control.json")), folder / "out/result.json"]:
            wrapped = path.with_name(path.name + ".gz")
            wrapped.write_bytes(gzip.compress(path.read_bytes(), mtime=0))
            wrapped.chmod(0o600)
            path.unlink()
        assert read_journal(config.journal, "r1") == report
        assert CheckpointStore(config, "r1").read(hashlib.sha256(saved).hexdigest()) == kept
        assert asyncio.run(ResearchResultArchive.acknowledged_research(
            folder / "out", reservation=reservation, config=config, request=request,
            max_bytes=50000000, max_reservation_bytes=10000)) == (receipt, result)
        assert ask("research", "--check", str(folder / "out"), "--with-records")[0] == 0


def compressed_native_research_is_read(root: Path) -> None:
    from ghimera.config import GhimeraConfig
    from ghimera.continuation import CheckpointStore
    from ghimera.refusals import GhimeraRefused
    from ghimera.research_types import ResearchRequest
    from ghimera.result_archive import ArchiveReservation, ResearchResultArchive

    environment = dict(os.environ, GHN_RESEARCH_RUNS=str(root), GHIMERA_JOURNAL_STORAGE="gzip",
                       GHIMERA_RESULT_STORAGE="gzip")
    done = subprocess.run([tests, "native_research_runs_are_left"], env=environment,
                          capture_output=True, text=True, timeout=60)
    assert done.returncode == 0, done.stdout + done.stderr
    for name in ("paused", "finished"):
        folder = root / name
        config = GhimeraConfig.model_validate_json((folder / "recipe.json").read_bytes())
        request = ResearchRequest.model_validate_json((folder / "question.json").read_bytes())
        report = read_journal(config.journal, "r1")
        journal = folder / "runs/r1"
        checkpoint = gzip.decompress((journal / "checkpoint.json.gz").read_bytes())
        saved = CheckpointStore(config, "r1").read(hashlib.sha256(checkpoint).hexdigest())
        assert saved.model_dump_json().encode() == checkpoint and saved.request == request
        ledger = journal / "ledger.jsonl.bgz"
        data = ledger.read_bytes()
        assert len(gzip.decompress(data).splitlines()) == len(report.rows)
        if name == "paused":
            ledger.write_bytes(data[:-1])
            cut = read_journal(config.journal, "r1")
            assert cut.incomplete_tail and cut.rows == report.rows[:-1]
            continue
        reservation = ArchiveReservation(
            schema="ghimera.command-output/1", run_id="r1",
            config_sha256=hashlib.sha256(config.model_dump_json().encode()).hexdigest(), request_sha256=request.content_digest())
        receipt, result = asyncio.run(ResearchResultArchive.acknowledged_research(
            folder / "out", reservation=reservation, config=config, request=request,
            max_bytes=50000000, max_reservation_bytes=10000))
        assert report.state == "complete" and result.status == "answered" and receipt.documents == 3
        assert ask("research", "--check", str(folder / "out"), "--with-records")[0] == 0
        ledger.write_bytes(data[:-1])
        with pytest.raises(GhimeraRefused):
            read_journal(config.journal, "r1")
        assert ask("research", "--check", str(folder / "out"), "--with-records")[0] != 0


def kept_versions_are_shared(root: Path) -> None:
    from ghimera.models import Page
    from ghimera.source_refresh import SourceRefreshKey, SourceRefreshStore
    from ghimera.source_refresh_config import SourceRefreshConfig

    url = "https://site.test/"
    path, policy = root / "versions.toml", dict(
        schema="ghimera.source-refresh/1", directory=str(root / "versions"), create_if_missing=True, urls=[url],
        max_versions=9, max_record_bytes=9000, max_store_bytes=90000, max_validator_age_seconds=60.0,
        database_timeout_seconds=2.0)
    path.write_text("[source_refresh]\n" + "".join(f"{key} = {json.dumps(value)}\n" for key, value in policy.items()))
    store = SourceRefreshStore(SourceRefreshConfig.model_validate(policy))
    key = SourceRefreshKey(schema="ghimera.source-refresh-key/1", url=url, route="direct_impersonated", representation_sha256="a" * 64)
    body = b"<a href='/news/1'>\xe8\xa8\x98</a>"
    asyncio.run(store.capture(key, Page(url=url, final_url=url, status=200, content_type="text/html", body=body, headers=(("etag", '"1"'),))))
    asyncio.run(store.invalidate(key))
    _, said = ask("source-versions", "--config", str(path))
    first, second = map(json.loads, said.splitlines())
    assert first["sha256"] == hashlib.sha256(body).hexdigest() and first["bytes"] == len(body) and "note" in second

    pages, specs = root / "pages", root / "watch.toml"
    (pages / "bodies").mkdir(parents=True)
    (pages / "bodies" / "0").write_bytes(b"<p>from the native collector</p>")
    (pages / "index.jsonl").write_text(json.dumps(
        {"url": url, "status": 200, "body": "0", "headers": {"content-type": "text/html", "etag": '"2"'}}) + "\n")
    specs.write_text(f"""schema = "ghimera.watch/1"
watch_id = "v"
title = "V"
record_source = "outlet_fetch"
schedule = "0 * * * *"
[[sites]]
site_id = "s"
hosts = ["site.test"]
seeds = [{{ url = "{url}", kind = "item" }}]
""")
    (root / "decisions.toml").write_text("""schema = "ghimera.decisions/1"
[[decision]]
id = "d"
sources = ["*"]
hosts = ["site.test"]
decision = "collect"
""")
    ask("run", "--state", str(root / "state"), "--out", str(root / "out"), "--decisions", str(root / "decisions.toml"),
        "--egress", "test", "--replay", str(pages), "--source-versions", str(path), str(specs))
    versions = asyncio.run(store.versions())
    assert [row.page.body if row.page else None for row in versions] == [body, None, b"<p>from the native collector</p>"]


for check in (
    native_research_is_read,
    compressed_native_research_is_read,
    kept_versions_are_shared,
    python_runs_are_read,
    model_calls_and_pages_are_continued,
    searches_are_continued,
    encoding_calls_are_continued,
    a_librarys_decision_is_accepted,
):
    with tempfile.TemporaryDirectory() as name:
        check(Path(name))
    print("ok  ", check.__name__)
