"""GoalSpider's priority frontier and self-grade, without its clients or hidden fallback."""

import asyncio
import hashlib
import heapq
import inspect
import os
import time
from collections.abc import Callable, Iterator
from contextlib import contextmanager, nullcontext
from pathlib import Path
from typing import TYPE_CHECKING, Literal

from ghimera.config import GhimeraConfig
from ghimera.content_dedup import ContentIndex
from ghimera.execution import StageSlots
from ghimera.extraction_attempts import (
    ExtractionCancelled,
    ExtractionFailure,
    HtmlExtractionAttempt,
)
from ghimera.fetch import FetchLadder
from ghimera.graph import DirectoryGraphSink, GraphSink, ResearchGraph
from ghimera.identity_automation import IdentityProposer, IdentityReviewer, IdentityStage
from ghimera.judgment_context import select_scored_windows
from ghimera.judgment_types import (
    DocumentJudgmentEvidence,
    JudgmentContextReservation,
    reading_disposition,
)
from ghimera.ledger import Ledger
from ghimera.local_input_types import LocalDocumentSeed
from ghimera.local_inputs import (
    LocalInputAcknowledgementLost,
    LocalInputFailure,
    LocalInputLoader,
    LocalInputSnapshot,
)
from ghimera.model_retry import retry_transient
from ghimera.model_work import ModelInvocation, port_input, record_output, validate_model_rows
from ghimera.models import (
    Document,
    DuplicateOccurrence,
    Extracted,
    Goal,
    Harvest,
    LedgerRow,
    LinkCandidate,
    ModelIdentity,
    Page,
    Receipt,
    RetainedOriginal,
    Scope,
    StopReason,
    Verdict,
    count_fetch_attempts,
)
from ghimera.pdf_transcription import PdfTranscriptionStage
from ghimera.ports import Extractor, Judge, ScoredDocumentJudge
from ghimera.reference_types import DocumentReference, SearchReference
from ghimera.references import ReferenceBook
from ghimera.refusals import (
    BoundExceeded,
    GhimeraRefused,
    ModelCancelled,
    ModelFailure,
    RefusalCode,
    refusal_detail,
)
from ghimera.scoring import Scorer
from ghimera.semantic_graph import SemanticExtractor, SemanticReviewer, SemanticStage
from ghimera.semantic_recovery import SemanticRecoveryStopped
from ghimera.session_state import SessionState
from ghimera.source_acquisition import SourceAcquisitionRead, SourceAcquisitionSnapshot
from ghimera.source_acquisition_types import SourceAcquisitionReturn
from ghimera.source_completion import SourceCompletionRuntime
from ghimera.source_processing import SourceProcessingRead
from ghimera.source_processing_work import SourceProcessingWork
from ghimera.source_work_types import (
    LocalSourceRequest,
    SourceCoordinates,
    SourceOperation,
    SourceRequest,
)
from ghimera.spend import RunSpend
from ghimera.visual_evidence import graph_visual_readings, project_visuals
from ghimera.visual_stage import VisualStage
from ghimera.visual_types import ImageEvidence

CollectionStop = StopReason | Literal["round_limit"]
# Refusals that mean the core or an adapter broke its contract; these still fail
# a run. Every other refusal (an outage, an input bound) belongs to one page.
CONTRACT_FAILURES = frozenset(
    {
        RefusalCode.ADAPTER_CONTRACT,
        RefusalCode.LEDGER_SINK_FAILED,
        RefusalCode.GRAPH_CONTRACT,
        RefusalCode.GRAPH_SINK_FAILED,
        RefusalCode.RESEARCH_CONTRACT,
    }
)


def unjudged(extracted: Extracted, failure: GhimeraRefused) -> tuple[Verdict, Literal["accept"]]:
    """A kept page the served judge could not judge; never a relevance claim."""
    return Verdict(
        decision="accept",
        kind="unjudged",
        publisher="unknown",
        language=extracted.language or "und",
        reason=refusal_detail(f"unjudged: judge refused {failure.code.value}: {failure.detail}"),
        relevance="unjudged",
    ), "accept"


AcquisitionControl = Callable[[SourceOperation, int, int], SourceAcquisitionSnapshot]

if TYPE_CHECKING:
    from ghimera.graph_types import GraphBatch
    from ghimera.research_recovery_types import ResearchRecoveryRead
    from ghimera.research_types import Question
    from ghimera.source_completion import SourceCompletionSnapshot
    from ghimera.source_work import SourceWorkStore, SourceWorkToken


def accepts_questions(method: Callable[..., object]) -> bool:
    try:
        parameters = inspect.signature(method).parameters
    except (TypeError, ValueError):
        return False
    return "questions" in parameters or any(
        item.kind is inspect.Parameter.VAR_KEYWORD for item in parameters.values()
    )


class CollectionSession:
    """One run's state, reused by research rounds without resetting its spend."""

    def __init__(
        self,
        goal: Goal,
        spend: RunSpend,
        ledger: Ledger,
        graph: ResearchGraph | None,
        source_work: "SourceWorkStore | None" = None,
    ) -> None:
        self.goal, self.spend, self.ledger, self.graph = goal, spend, ledger, graph
        self.source_work = source_work
        self._processing: SourceProcessingWork | None = None
        self._processing_read: SourceProcessingRead | None = None
        self._documents: dict[str, Document] = {}
        self._retained_sources: dict[str, RetainedOriginal] = {}
        self._frontier: list[tuple[float, str, int]] = []
        self._local_frontier: list[LocalSourceRequest] = []
        self._visited: set[str] = set()
        self._reference_book = ReferenceBook(spend.config)
        self._reference_scopes: dict[str, Scope] = {}
        self._reference_hops: dict[str, int] = {}
        self._reference_origins: dict[str, str] = {}
        self._window_start, self._window_new, self._last_grade = 0, 0, 0
        self._driving = False
        self._closed = False
        self._operating = False
        self._slots = StageSlots(spend.config.execution, spend)
        self._semantic_locks: dict[str, asyncio.Lock] = {}
        self._semantic_sources: set[str] = set()
        self._content = ContentIndex(spend.config.dedup) if spend.config.dedup is not None else None
        # The cause carried by a `failed` stop row.
        self.failure_detail: str | None = None
        # Where a page that yielded no text at all keeps its fetched bytes.
        self.refused_archive: Path | None = None
        # The research plan's current sub-questions, handed to the judge so a reading
        # can say which of them a page informs. Empty outside research.
        self.reading_questions: tuple[Question, ...] = ()
        # Link leads a reading asked the frontier to fetch, in order.
        self.followed_leads: list[str] = []

    @property
    def documents(self) -> tuple[Document, ...]:
        return tuple(self._documents.values())

    def close(self) -> None:
        """Release this run's persistence owners even after cancelled collection."""
        if self._operating:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        self._closed = True
        try:
            if self.source_work is not None:
                self.source_work.close()
        finally:
            self.ledger.close()

    @property
    def evidence_documents(self) -> tuple[Document, ...]:
        return tuple(item for doc in self.documents for item in doc.evidence_sources())

    def reference_hops(self, url: str) -> int:
        return self._reference_hops.get(url, 0)

    @property
    def reference_hosts(self) -> tuple[str, ...]:
        return self._reference_book.extra_hosts

    def reference_origin(self, url: str) -> str | None:
        return self._reference_origins.get(url)

    def source_coordinates(self, scope: Scope, url: str, depth: int) -> SourceCoordinates:
        return SourceCoordinates(
            url=url,
            scope=self._reference_scopes.get(url, scope),
            depth=depth,
            reference_hops=self.reference_hops(url),
            reference_origin=self.reference_origin(url),
        )

    def queue_source(self, scope: Scope, url: str, depth: int, priority: float) -> None:
        """Acknowledge scheduler intent before mutating the in-memory frontier."""
        if self.source_work is not None:
            self.source_work.enqueue(
                self.source_coordinates(scope, url, depth), priority, self.ledger.next_sequence
            )
        heapq.heappush(self._frontier, (priority, url, depth))

    def discard_source(self, scope: Scope, url: str, depth: int, reason: str) -> None:
        if self.source_work is not None:
            self.source_work.discard_queued(
                self.source_coordinates(scope, url, depth), reason, self.ledger.next_sequence
            )

    def claim_cited_by(self, document: Document) -> bool:
        """Reserve a source-derived query once, before I/O, across research rounds."""
        policy = self.spend.config.references
        if (
            policy is None
            or not policy.discover_cited_by
            or self.reference_hops(document.url) >= policy.max_hops
        ):
            return False
        return self._reference_book.claim_query(document)

    def checkpoint_state(self) -> SessionState:
        if self._closed or self._operating or not self.spend.quiescent:
            raise ValueError("checkpoint requires a quiescent live collection session")
        if self.source_work is not None:
            self.source_work.assert_quiescent()
        return self._state()

    def acquisition_state(self, operation_id: str) -> SessionState:
        if (
            self._closed
            or self._operating
            or not self.spend.quiescent
            or self.source_work is None
            or not self._driving
        ):
            raise ValueError("acquisition capture needs ended I/O under its native serial driver")
        self.source_work.acquisition_state(operation_id)
        return self._state()

    def _state(self) -> SessionState:
        state = SessionState(
            frontier=tuple(self._frontier),
            visited=tuple(sorted(self._visited)),
            reference_hosts=self.reference_hosts,
            reference_scopes=self._reference_scopes,
            reference_hops=self._reference_hops,
            reference_origins=self._reference_origins,
            window_start=self._window_start,
            window_new=self._window_new,
            last_grade=self._last_grade,
            semantic_sources=tuple(sorted(self._semantic_sources)),
            content_revisions=self._content.revisions if self._content is not None else (),
            local_frontier=tuple(self._local_frontier),
        )
        if self.source_work is not None:
            self.source_work.verify_frontier(state)
        return state

    @contextmanager
    def serial_driver(self) -> Iterator[None]:
        """Own one serial driver, independently from its naturally ended I/O."""
        if self._closed or self._operating or self._driving:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        self._driving = True
        try:
            yield
        finally:
            self._driving = False

    @contextmanager
    def operation(self) -> Iterator[None]:
        """One driver per run; no checkpoint/finish over unacknowledged tasks."""
        if self._closed or self._operating:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        self._operating = True
        try:
            yield
        finally:
            self._operating = False

    def restore_state(self, state: SessionState, harvest: Harvest) -> None:
        if state.local_frontier and self.source_work is None:
            raise ValueError("local pending work requires its owning source store")
        if self.source_work is not None:
            self.source_work.verify_frontier(state)
        self._documents = {doc.sha256: doc for doc in harvest.documents}
        self._retained_sources = {
            item.origin.document_sha256: item for item in harvest.retained_sources
        }
        self._frontier = list(state.frontier)
        self._local_frontier = list(state.local_frontier)
        heapq.heapify(self._frontier)
        self._visited = set(state.visited)
        self._reference_book.restore(harvest.ledger, state.reference_hosts)
        self._reference_scopes = dict(state.reference_scopes)
        self._reference_hops = dict(state.reference_hops)
        self._reference_origins = dict(state.reference_origins)
        self._window_start, self._window_new = state.window_start, state.window_new
        self._last_grade = state.last_grade
        observed = {
            row.semantic_window.graph_document_id
            for row in harvest.ledger
            if row.semantic_window is not None
        }
        observed.update(
            row.semantic_refusal.graph_document_id
            for row in harvest.ledger
            if row.semantic_refusal is not None and row.semantic_refusal.continued
        )
        if set(state.semantic_sources) != observed:
            raise ValueError("restored semantic work requires acknowledged observations")
        self._semantic_sources = set(state.semantic_sources)
        if self._content is not None:
            for doc in harvest.documents:
                self._content.add(doc)
            self._content.restore_revisions(state.content_revisions, harvest.source_documents)
        elif state.content_revisions:
            raise ValueError("restored content index requires its original recipe")


class GoalLoop:
    def __init__(
        self,
        *,
        config: GhimeraConfig,
        fetcher: FetchLadder,
        extractor: Extractor,
        scorer: Scorer,
        judge: Judge,
        semantic_extractor: SemanticExtractor | None = None,
        semantic_reviewer: SemanticReviewer | None = None,
        identity_proposer: IdentityProposer | None = None,
        identity_reviewer: IdentityReviewer | None = None,
        graph_sink: GraphSink | None = None,
        visual_stage: VisualStage | None = None,
        pdf_transcription: PdfTranscriptionStage | None = None,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        self._config = config
        self._fetcher = fetcher
        self._extractor = extractor
        extractor.validate_config(config)
        if (config.pdf_transcription is None) != (pdf_transcription is None) or (
            pdf_transcription is not None and pdf_transcription.config != config.pdf_transcription
        ):
            raise ValueError("PDF transcription recipe and bound stage must be supplied together")
        self._pdf_transcription = pdf_transcription
        self._scorer = scorer
        scorer.validate_config(config)
        self._judge = judge
        self._graph_sink = graph_sink
        self._visuals = visual_stage
        if (config.visuals is None) != (visual_stage is None) or (
            visual_stage is not None and visual_stage.config != config.visuals
        ):
            raise ValueError("visual recipe and bound stage must be supplied together")
        if (config.semantics is not None) != (semantic_extractor is not None):
            raise ValueError("semantic policy and extractor must be supplied together")
        if semantic_extractor is None and semantic_reviewer is not None:
            raise ValueError("semantic reviewer requires its extractor")
        self._semantics = (
            SemanticStage(config, semantic_extractor, reviewer=semantic_reviewer)
            if semantic_extractor is not None
            else None
        )
        if (config.identity_automation is not None) != (
            identity_proposer is not None and identity_reviewer is not None
        ):
            raise ValueError("identity automation requires both separately bound native ports")
        if config.identity_automation is None and (
            identity_proposer is not None or identity_reviewer is not None
        ):
            raise ValueError("identity ports require an explicit automation policy")
        self._identity = (
            IdentityStage(config, identity_proposer, identity_reviewer)
            if identity_proposer is not None and identity_reviewer is not None
            else None
        )
        if judge.model.location == "external":
            raise GhimeraRefused(RefusalCode.MODEL_UNAVAILABLE)
        self._clock = clock

    @property
    def config(self) -> GhimeraConfig:
        return self._config

    @property
    def judge_model(self) -> ModelIdentity:
        return self._judge.model

    async def open(self, goal: Goal, *, run_id: str | None = None) -> CollectionSession:
        spend = RunSpend(self._config, self._clock)
        if self._config.journal is not None:
            if run_id is None:
                raise GhimeraRefused(RefusalCode.LEDGER_SINK_FAILED)
            # Load the storage adapter only when selected. Importing it in the
            # package initializer also executes it before `python -m` inspection.
            from ghimera.journal import DirectoryLedgerSink

            ledger = Ledger(sink=DirectoryLedgerSink(self._config, run_id, goal, self._judge.model))
        else:
            ledger = Ledger()
        source_work = None
        try:
            if self._config.source_work is not None:
                from ghimera.source_work import SourceWorkStore

                if run_id is None:
                    raise ValueError("source work requires an explicit run identity")
                source_work = SourceWorkStore.open(self._config, run_id, goal, self._judge.model)
            graph = None
            if self._config.graph is not None and self._config.graph.enabled:
                if run_id is None:
                    raise GhimeraRefused(RefusalCode.GRAPH_CONTRACT)
                sink = (
                    self._graph_sink
                    if self._graph_sink is not None
                    else DirectoryGraphSink(self._config.graph, run_id)
                )
                graph = ResearchGraph(
                    self._config.graph,
                    run_id,
                    sink,
                    identity_config=self._config
                    if self._config.identity_automation is not None
                    else None,
                    identity_ledger=ledger
                    if self._config.identity_automation is not None
                    else None,
                )
                await graph.start(goal.text)
                for seed in goal.seeds:
                    await graph.discovered(seed, graph.intent_id)
            session = CollectionSession(goal, spend, ledger, graph, source_work)
            session.refused_archive = self._refused_archive(run_id)
            return session
        except BaseException:
            if source_work is not None:
                source_work.close()
            ledger.close()
            raise

    async def restore(
        self,
        run_id: str,
        harvest: Harvest,
        state: SessionState,
        *,
        search_calls: int,
        downtime_seconds: float,
        model_return: "ResearchRecoveryRead | None" = None,
        acquisition: SourceAcquisitionRead | None = None,
        processing: SourceProcessingRead | None = None,
    ) -> CollectionSession:
        """Resume the exact durable run; no new identity, calls or spend reset."""
        from ghimera.journal import DirectoryLedgerSink

        if (
            harvest.receipt.effective_config != self._config
            or harvest.receipt.judge != self._judge.model
        ):
            raise ValueError("continuation requires the original collection recipe and judge")
        rows, receipt = harvest.ledger, harvest.receipt
        if processing is not None:
            if (
                model_return is not None
                or acquisition is not None
                or processing.cursor.original.progress.harvest != harvest
                or processing.cursor.original.session != state
            ):
                raise ValueError("processing requires its original exact session/control")
            rows = processing.journal.rows
            from ghimera.run_encoding import encoding_usage

            encoding_calls, encoding_chars = encoding_usage(self._config, rows)
            receipt = receipt.model_copy(
                update={
                    "judge_calls": validate_model_rows(self._config.model_work, rows),
                    "fetches": count_fetch_attempts(self._config, rows),
                    "bytes_read": sum(row.bytes_read for row in rows),
                    "encoding_calls": encoding_calls,
                    "encoding_chars": encoding_chars,
                }
            )
        if acquisition is not None and (
            model_return is not None
            or acquisition.snapshot.progress.harvest != harvest
            or acquisition.snapshot.session != state
            or acquisition.snapshot.run_id != run_id
        ):
            raise ValueError("acquisition must preserve its exact original session snapshot")
        if model_return is not None:
            from ghimera.journal_types import canonical
            from ghimera.research_recovery_store import ResearchRecoveryStore

            policy = self._config.research_recovery
            if policy is None or model_return.snapshot.progress.harvest != harvest:
                raise ValueError("model return must preserve its exact collection snapshot")
            # Revalidate the original private snapshot and its admitted tail,
            # then let the native writer lease fence changes since this read.
            verified = ResearchRecoveryStore(self._config, run_id, policy).read(
                hashlib.sha256(canonical(model_return.snapshot)).hexdigest(),
                expected_models=model_return.snapshot.models,
                decision=model_return.decision,
                attempt=model_return.attempt,
                observe_unknown=model_return.observation is not None
                and model_return.decision is None,
            )
            if verified != model_return:
                raise ValueError("model return changed before native session restoration")
            rows = verified.journal.rows
            receipt = receipt.model_copy(
                update={
                    "judge_calls": validate_model_rows(self._config.model_work, rows),
                    "fetches": count_fetch_attempts(self._config, rows),
                    "bytes_read": sum(row.bytes_read for row in rows),
                }
            )
            if model_return.snapshot.phase == "query":
                search_calls += sum(
                    row.query_reservation is not None
                    and row.query_reservation.channel == "discovery"
                    for row in rows[len(harvest.ledger) :]
                )
        sink = DirectoryLedgerSink(
            self._config, run_id, harvest.goal, self._judge.model, resume_rows=rows
        )
        ledger = Ledger(sink=sink, restored_rows=rows)
        source_work = None
        try:
            if self._config.source_work is not None:
                from ghimera.source_work import SourceWorkStore

                source_work = SourceWorkStore.resume(
                    self._config, run_id, len(rows), acquisition=acquisition, processing=processing
                )
            spend = RunSpend(self._config, self._clock)
            admission = (
                (model_return.decision or model_return.attempt)
                if model_return is not None
                else None
            )
            spend.restore(receipt, rows, search_calls, downtime_seconds, admission)
            graph = None
            if self._config.graph is not None and self._config.graph.enabled:
                graph_sink = self._graph_sink or DirectoryGraphSink(self._config.graph, run_id)
                graph = ResearchGraph(
                    self._config.graph,
                    run_id,
                    graph_sink,
                    identity_config=self._config
                    if self._config.identity_automation is not None
                    else None,
                    identity_ledger=ledger
                    if self._config.identity_automation is not None
                    else None,
                )
                prepared = (
                    tuple(item.batch for item in processing.cursor.graph_commits)
                    if processing is not None
                    else ()
                )

                def verify_source_batch(owner: ResearchGraph, batch: "GraphBatch") -> None:
                    if (
                        processing is None
                        or processing.operation.page is None
                        or processing.cursor.extracted is None
                    ):
                        raise ValueError("prepared graph lacks original source/parser reading")
                    page, extracted = processing.operation.page, processing.cursor.extracted
                    revision = self._extraction_revision(extracted)
                    document = owner.document_node(
                        page.final_url,
                        page.body,
                        extracted.text,
                        revision,
                        transport=page.transport,
                        local_input=page.local_input,
                        human_browser=page.human_browser,
                        source_refresh=page.source_refresh,
                        pdf_reading=extracted.pdf_transcription.graph_reading()
                        if extracted.pdf_transcription is not None
                        else None,
                    )
                    try:
                        owner.validate_document_commit(batch, document, page.final_url, revision)
                    except ValueError:
                        if not isinstance(processing.operation.request, LocalSourceRequest):
                            raise
                        graph_policy = self._config.graph
                        if graph_policy is None:
                            raise ValueError("source recovery lost original graph policy") from None
                        parent = owner.node(
                            "intent", run_id, harvest.goal.text, graph_policy.profile_version
                        )
                        owner.validate_discovery_commit(batch, page.url, parent.id)

                if processing is not None:
                    persisted = await graph_sink.replay()
                    if any(
                        item.acknowledged and item.batch.sequence >= len(persisted)
                        for item in processing.cursor.graph_commits
                    ):
                        raise ValueError("original acknowledged graph batch is missing")
                await graph.start(
                    harvest.goal.text,
                    expected=harvest.graph,
                    prepared=prepared,
                    verify_prepared=verify_source_batch if prepared else None,
                )
                if processing is not None and source_work is not None and prepared:
                    from ghimera.source_processing import SourceGraphCommit, SourceProcessingCursor

                    source_work.save_processing(
                        SourceProcessingCursor.model_validate(
                            dict(
                                processing.cursor.model_dump(),
                                graph_commits=tuple(
                                    SourceGraphCommit(batch=batch, acknowledged=True)
                                    for batch in prepared
                                ),
                            )
                        )
                    )
                if processing is None and graph.snapshot() != harvest.graph:
                    raise ValueError("graph changed after the research checkpoint; reconcile first")
            session = CollectionSession(harvest.goal, spend, ledger, graph, source_work)
            session.refused_archive = self._refused_archive(run_id)
            session.restore_state(state, harvest)
            session._processing_read = processing
            return session
        except BaseException:
            if source_work is not None:
                source_work.close()
            ledger.close()
            raise

    def source_runtime(self) -> SourceCompletionRuntime:
        return SourceCompletionRuntime(
            extractor_revision=self._extractor.revision,
            scorer_name=self._scorer.name,
            scorer_cost=self._scorer.cost,
            judge=self._judge.model,
        )

    async def run(self, goal: Goal, scope: Scope, *, run_id: str | None = None) -> Harvest:
        session = await self.open(goal, run_id=run_id)
        try:
            stop = await self.collect(session, scope, goal.seeds)
            if stop == "round_limit":
                raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
            return self.finish(session, stop)
        finally:
            session.close()

    async def import_local(
        self,
        session: CollectionSession,
        seeds: tuple[LocalDocumentSeed, ...],
        *,
        acquisition_control: AcquisitionControl | None = None,
        acquisition: SourceAcquisitionRead | None = None,
    ) -> None:
        acquired = None
        if acquisition is not None:
            if (
                session.source_work is None
                or acquisition_control is None
                or acquisition.snapshot.runtime != self.source_runtime()
                or acquisition.snapshot.phase != "initial_local"
            ):
                raise ValueError(
                    "owned acquisition requires exact native runtime/control admission"
                )
            acquired = session.source_work.admitted_token(acquisition)
        if acquisition_control is not None:
            with session.serial_driver():
                await self._import_local(
                    session, seeds, acquisition_control=acquisition_control, acquired=acquired
                )
                with session.operation():
                    await self._resolve_identity(session)
            return
        with session.operation():
            await self._import_local(session, seeds)
            await self._resolve_identity(session)

    async def _resolve_identity(self, session: CollectionSession) -> None:
        if self._identity is not None:
            if session.graph is None or session.spend.config != self._config:
                raise GhimeraRefused(RefusalCode.GRAPH_CONTRACT)
            await self._identity.run(
                session.goal.text, session.graph, session.spend, session.ledger
            )

    async def resolve_identity(self, session: CollectionSession) -> None:
        """Research boundary: all source tasks have finished before cross-document work."""
        with session.operation():
            await self._resolve_identity(session)

    def _commit_acquisition(
        self,
        session: CollectionSession,
        token: "SourceWorkToken",
        page: Page,
        control: AcquisitionControl,
        starting_fetches: int,
    ) -> None:
        work = session.source_work
        if (
            work is None
            or session._operating
            or not session.spend.quiescent
            or not session._driving
        ):
            raise ValueError(
                "acquisition commit requires ended native read under its serial driver"
            )
        original = work.pending_operation(token)
        sequence = session.ledger.next_sequence
        session.ledger.append(
            LedgerRow(
                sequence=sequence,
                event="source_acquisition",
                url=page.url,
                reason="native_original_returned_before_processing",
                source_acquisition=SourceAcquisitionReturn(
                    schema="ghimera.source-acquisition-return/1",
                    operation_id=token.operation_id,
                    request_sha256=hashlib.sha256(
                        original.request.model_dump_json().encode()
                    ).hexdigest(),
                    page_sha256=hashlib.sha256(page.model_dump_json().encode()).hexdigest(),
                    source_sha256=hashlib.sha256(page.body).hexdigest(),
                    source_url=page.url,
                    kind="owned_file"
                    if isinstance(original.request, LocalSourceRequest)
                    else "fetched",
                ),
            )
        )
        work.acquired(token, page, control=lambda item: control(item, sequence, starting_fetches))

    async def process_acquisition(
        self, session: CollectionSession, admission: SourceAcquisitionRead
    ) -> CollectionStop | None:
        work = session.source_work
        if (
            work is None
            or not isinstance(admission.operation.request, SourceRequest)
            or admission.snapshot.runtime != self.source_runtime()
        ):
            raise ValueError("fetched acquisition requires its original native source request")
        token = work.admitted_token(admission)
        request = admission.operation.request
        with (
            session.serial_driver()
            if self._config.research_recovery is not None
            and self._config.research_recovery.source_processing is not None
            else nullcontext()
        ):
            with session.operation():
                result = await self._collect_source(
                    session, request.scope, request.url, request.depth, acquired=token
                )
        if (
            result is None
            and session.spend.page_fetches - session._window_start >= self._config.saturation_window
        ):
            if session._window_new < self._config.saturation_min_new:
                return "saturated"
            session._window_start, session._window_new = session.spend.page_fetches, 0
        return result

    async def process_processing(
        self, session: CollectionSession, admission: SourceProcessingRead
    ) -> CollectionStop | None:
        from ghimera.source_work import SourceWorkToken

        work = session.source_work
        original = admission.operation
        page = original.page
        if (
            work is None
            or page is None
            or session._processing_read != admission
            or admission.cursor.original.runtime != self.source_runtime()
        ):
            raise ValueError("processing lost its exact original native source/runtime")
        token = SourceWorkToken(original.operation_id, work.report().journal_header_sha256)
        request = original.request
        scope = request.scope if isinstance(request, SourceRequest) else None
        depth = request.depth if isinstance(request, SourceRequest) else 0
        parent_hops = request.reference_hops if isinstance(request, SourceRequest) else 0
        try:
            with session.serial_driver(), session.operation():
                result = await self._process_page(
                    session, page, request.url, depth, scope, parent_hops
                )
                work.processed(token, result, session.ledger.next_sequence)
        except asyncio.CancelledError:
            session.ledger.append(
                LedgerRow(
                    sequence=session.ledger.next_sequence,
                    event="refusal",
                    url=request.url,
                    refusal=RefusalCode.EXTRACTION_FAILED,
                    reason="source_processing_cancelled",
                )
            )
            work.refused(
                token, "source_processing_cancelled", session.ledger.next_sequence, cancelled=True
            )
            raise
        except (GhimeraRefused, TimeoutError) as exc:
            code = exc.code if isinstance(exc, GhimeraRefused) else RefusalCode.BOUND_EXCEEDED
            if code in {RefusalCode.GRAPH_CONTRACT, RefusalCode.GRAPH_SINK_FAILED}:
                raise
            session.ledger.append(
                LedgerRow(
                    sequence=session.ledger.next_sequence,
                    event="refusal",
                    url=request.url,
                    refusal=code,
                    reason=code.value,
                )
            )
            work.refused(token, code.value, session.ledger.next_sequence)
            raise
        if session.spend.page_fetches - session._window_start >= self._config.saturation_window:
            if session._window_new < self._config.saturation_min_new:
                return "saturated"
            session._window_start, session._window_new = session.spend.page_fetches, 0
        return None

    async def _import_local(
        self,
        session: CollectionSession,
        seeds: tuple[LocalDocumentSeed, ...],
        *,
        acquisition_control: AcquisitionControl | None = None,
        acquired: "SourceWorkToken | None" = None,
    ) -> None:
        """Admit local snapshots before planning, through the shared document pipeline."""
        if session._closed or session.spend.config != self._config:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        policy = self._config.local_inputs
        if seeds and policy is None:
            raise GhimeraRefused(RefusalCode.LOCAL_INPUT_FAILED)
        if policy is None:
            return
        loader = LocalInputLoader(policy)
        spend, ledger = session.spend, session.ledger
        requests = tuple(
            LocalSourceRequest(
                schema="ghimera.local-source-request/1",
                seed=LocalDocumentSeed.model_validate(item.model_dump()),
                policy_digest=policy.content_digest(),
            )
            for item in seeds
        )
        queued = session.source_work is not None and (
            self._config.source_work is not None and self._config.source_work.frontier is not None
        )
        if queued and session.source_work is not None:
            session.source_work.enqueue_local_batch(requests, ledger.next_sequence)
            for request in requests:
                if request not in session._local_frontier:
                    session._local_frontier.append(request)
            requests = tuple(session._local_frontier)
        if acquired is not None:
            if session.source_work is None:
                raise ValueError("acquired local source lost native store")
            original = session.source_work.acquired_operation(acquired)
            if not isinstance(original.request, LocalSourceRequest):
                raise ValueError("local cursor cannot adopt fetched source")
            requests = (original.request,) + requests
        for request in requests:
            seed = request.seed
            work, token = session.source_work, None
            try:
                page, code, cancelled = None, None, False
                if acquired is not None and work is not None:
                    token = acquired
                    page = work.acquired_operation(token).page
                    acquired = None
                else:
                    with session.operation() if acquisition_control is not None else nullcontext():
                        if work is not None:
                            if not policy.permits(seed.path):
                                raise GhimeraRefused(RefusalCode.LOCAL_INPUT_FAILED)
                            token = work.begin_local(request, ledger.next_sequence)
                            if queued:
                                session._local_frontier.remove(request)
                        snapshot, code, cancelled = await self._read_local(session, loader, seed)
                        if snapshot is not None:
                            page = Page(
                                url=seed.source_id,
                                final_url=seed.source_id,
                                status=200,
                                content_type=seed.content_type,
                                body=snapshot.raw,
                                local_input=snapshot.evidence,
                            )
                            if (
                                work is not None
                                and token is not None
                                and acquisition_control is None
                            ):
                                work.acquired(token, page)
                    if (
                        page is not None
                        and token is not None
                        and work is not None
                        and acquisition_control is not None
                    ):
                        if cancelled or code is not None:
                            # Drained bytes remain known, but the already observed
                            # cancellation/refusal must not become a resumable cut.
                            work.acquired(token, page)
                        else:
                            self._commit_acquisition(
                                session, token, page, acquisition_control, spend.fetches
                            )
                if cancelled:
                    raise asyncio.CancelledError
                if code is not None:
                    raise GhimeraRefused(code)
                if page is None:
                    raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
                with session.operation() if acquisition_control is not None else nullcontext():
                    if work is not None and token is not None:
                        work.processing(token)
                    if session.graph is not None and (
                        self._config.research_recovery is None
                        or self._config.research_recovery.source_processing is None
                    ):
                        await session.graph.discovered(seed.source_id, session.graph.intent_id)
                    result = await self._process_page(session, page, seed.source_id, 0, None, 0)
                    if work is not None and token is not None:
                        work.processed(token, result, ledger.next_sequence)
            except asyncio.CancelledError:
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="refusal",
                        url=seed.source_id,
                        refusal=RefusalCode.LOCAL_INPUT_FAILED,
                        reason="local_document_processing_cancelled",
                    )
                )
                if work is not None and token is not None:
                    work.refused(
                        token,
                        "local_document_processing_cancelled",
                        ledger.next_sequence,
                        cancelled=True,
                    )
                raise
            except (GhimeraRefused, TimeoutError) as exc:
                if isinstance(exc, ExtractionFailure):
                    self._record_parse_attempts(ledger, exc.attempts)
                code = exc.code if isinstance(exc, GhimeraRefused) else RefusalCode.BOUND_EXCEEDED
                if code in {RefusalCode.GRAPH_CONTRACT, RefusalCode.GRAPH_SINK_FAILED}:
                    # A failed graph acknowledgement is unresolved, not a known refusal.
                    raise
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="refusal",
                        url=seed.source_id,
                        refusal=code,
                        reason="local_document_processing_refused",
                        detail=exc.detail
                        if isinstance(exc, GhimeraRefused)
                        else "a local document's deadline passed",
                    )
                )
                if work is not None and token is not None:
                    work.refused(token, code.value, ledger.next_sequence)
                if code in CONTRACT_FAILURES:
                    raise GhimeraRefused(
                        code, exc.detail if isinstance(exc, GhimeraRefused) else None
                    ) from None
                # One local document's refusal refuses that document only.

    async def _read_local(
        self, session: CollectionSession, loader: LocalInputLoader, seed: LocalDocumentSeed
    ) -> tuple[LocalInputSnapshot | None, RefusalCode | None, bool]:
        """Account and drain the bounded reader before acknowledging its outcome."""
        spend, ledger = session.spend, session.ledger
        allowance = spend.reserve_local_input()
        started = self._clock()
        snapshot, failure, code = None, None, None
        cancelled = False
        task = asyncio.create_task(asyncio.to_thread(loader.read, seed, max_bytes=allowance))
        try:
            try:
                snapshot = await asyncio.shield(task)
            except TimeoutError:
                code = RefusalCode.BOUND_EXCEEDED
            except asyncio.CancelledError:
                cancelled, code = True, RefusalCode.LOCAL_INPUT_FAILED
            except LocalInputFailure as exc:
                failure, code = exc, exc.code
            if code is not None and failure is None:
                # Preserve physical spend even when the caller cancels or times out.
                while True:
                    try:
                        snapshot = await asyncio.shield(task)
                        break
                    except asyncio.CancelledError:
                        if task.cancelled():
                            # Do not turn a lost reader acknowledgement into a zero-byte
                            # terminal cancellation. Its physical thread may still run.
                            raise LocalInputAcknowledgementLost(
                                "local read requires acknowledgement before reconciliation"
                            ) from None
                        cancelled = True
                    except LocalInputFailure as exc:
                        failure = exc
                        break
            read = (
                len(snapshot.raw)
                if snapshot is not None
                else (failure.bytes_read if failure is not None else 0)
            )
            ledger.append(
                LedgerRow(
                    sequence=ledger.next_sequence,
                    event="local_input",
                    url=seed.source_id,
                    bytes_read=read,
                    refusal=code,
                    local_input=snapshot.evidence
                    if snapshot is not None and code is None
                    else None,
                    reason="owned_local_snapshot" if code is None else "local_input_refused",
                    latency_seconds=max(0.0, self._clock() - started),
                )
            )
            spend.local_input_bytes += read
            spend.record_bytes(read)
            return snapshot, code, cancelled
        finally:
            spend.release_bytes(allowance)

    async def collect(
        self,
        session: CollectionSession,
        scope: Scope,
        seeds: tuple[str, ...],
        *,
        fetch_limit: int | None = None,
        allow_grade: bool = True,
        source_control: "Callable[[int, str], SourceCompletionSnapshot] | None" = None,
        starting_fetches: int | None = None,
        acquisition_control: AcquisitionControl | None = None,
    ) -> CollectionStop:
        if source_control is not None or acquisition_control is not None:
            policy = self._config.research_recovery
            if (
                policy is None
                or (source_control is not None and policy.source_completion is None)
                or (acquisition_control is not None and policy.source_acquisition is None)
                or self._config.execution is not None
                or session.source_work is None
                or allow_grade
                or fetch_limit is None
            ):
                raise ValueError(
                    "completed source control requires explicit serial research policy"
                )
            with session.serial_driver():
                return await self._collect_completed_serial(
                    session,
                    scope,
                    seeds,
                    fetch_limit=fetch_limit,
                    source_control=source_control,
                    starting_fetches=starting_fetches,
                    acquisition_control=acquisition_control,
                )
        if session._driving:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        with session.operation():
            if self._config.execution is not None:
                result = await self._collect_parallel(
                    session, scope, seeds, fetch_limit=fetch_limit, allow_grade=allow_grade
                )
            else:
                result = await self._collect_serial(
                    session, scope, seeds, fetch_limit=fetch_limit, allow_grade=allow_grade
                )
            if result != "failed":
                await self._resolve_identity(session)
            return result

    async def _collect_completed_serial(
        self,
        session: CollectionSession,
        scope: Scope,
        seeds: tuple[str, ...],
        *,
        fetch_limit: int,
        source_control: "Callable[[int, str], SourceCompletionSnapshot] | None",
        starting_fetches: int | None,
        acquisition_control: AcquisitionControl | None = None,
    ) -> CollectionStop:
        if session._closed or session.spend.config != self._config or fetch_limit <= 0:
            raise ValueError("source completion requires its original positive collection quantum")
        spend, work = session.spend, session.source_work
        if work is None:
            raise ValueError("completed source control lost its native store")
        start = spend.fetches if starting_fetches is None else starting_fetches
        if not 0 <= start <= spend.fetches:
            raise ValueError("original collection cursor exceeds acknowledged spend")
        for seed in seeds:
            if seed not in session._visited:
                session.queue_source(scope, seed, 0, -1.0)
        while session._frontier:
            if spend.fetches - start >= fetch_limit:
                return "round_limit"
            _, url, depth = heapq.heappop(session._frontier)
            if url in session._visited:
                session.discard_source(scope, url, depth, "already_visited")
                continue
            session._visited.add(url)
            completed: list[tuple[SourceWorkToken, Document | None]] = []
            acquired_pages: list[tuple[SourceWorkToken, Page]] = []

            def captured(
                token: "SourceWorkToken",
                document: Document | None,
                target: "list[tuple[SourceWorkToken, Document | None]]" = completed,
            ) -> None:
                target.append((token, document))

            with session.operation():
                result = await self._collect_source(
                    session,
                    scope,
                    url,
                    depth,
                    completion=captured,
                    acquisition=acquired_pages if acquisition_control is not None else None,
                )
            if acquired_pages and acquisition_control is not None:
                token, page = acquired_pages[0]
                self._commit_acquisition(session, token, page, acquisition_control, start)
                with session.operation():
                    result = await self._collect_source(
                        session, scope, url, depth, completion=captured, acquired=token
                    )
            stop: CollectionStop | None = result
            if (
                stop is None
                and spend.page_fetches - session._window_start >= self._config.saturation_window
            ):
                if session._window_new < self._config.saturation_min_new:
                    stop = "saturated"
                else:
                    session._window_start, session._window_new = spend.page_fetches, 0
            if completed:
                token, document = completed[0]

                def snapshot(result: CollectionStop | None = stop) -> "SourceCompletionSnapshot":
                    if source_control is None:
                        raise ValueError("completion control is not selected")
                    return source_control(start, result or "frontier_empty")

                work.processed(
                    token,
                    document,
                    session.ledger.next_sequence,
                    control=snapshot if source_control is not None else None,
                )
            if stop is not None:
                return stop
        return "frontier_empty"

    async def _collect_serial(
        self,
        session: CollectionSession,
        scope: Scope,
        seeds: tuple[str, ...],
        *,
        fetch_limit: int | None,
        allow_grade: bool,
    ) -> CollectionStop:
        if session._closed or session.spend.config != self._config:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        if fetch_limit is not None and fetch_limit <= 0:
            raise ValueError("collection quantum must be positive")
        spend = session.spend
        frontier, visited = session._frontier, session._visited
        for seed in seeds:
            if seed not in visited:
                session.queue_source(scope, seed, 0, -1.0)
        starting_fetches = spend.fetches
        stop: CollectionStop = "frontier_empty"
        while frontier:
            if fetch_limit is not None and spend.fetches - starting_fetches >= fetch_limit:
                stop = "round_limit"
                break
            _, url, depth = heapq.heappop(frontier)
            if url in visited:
                session.discard_source(scope, url, depth, "already_visited")
                continue
            visited.add(url)
            result = await self._collect_source(session, scope, url, depth)
            if result is not None:
                stop = result
                break
            if spend.page_fetches - session._window_start >= self._config.saturation_window:
                if session._window_new < self._config.saturation_min_new:
                    stop = "saturated"
                    break
                session._window_start, session._window_new = spend.page_fetches, 0
            if allow_grade and spend.fetches - session._last_grade >= self._config.grade_interval:
                result = await self._grade_prefix(session, session.documents, spend.fetches)
                if result is not None:
                    stop = result
                    break
        return stop

    async def _collect_source(
        self,
        session: CollectionSession,
        scope: Scope,
        url: str,
        depth: int,
        *,
        completion: "Callable[[SourceWorkToken, Document | None], None] | None" = None,
        acquisition: "list[tuple[SourceWorkToken, Page]] | None" = None,
        acquired: "SourceWorkToken | None" = None,
    ) -> CollectionStop | None:
        spend, ledger = session.spend, session.ledger
        work, token = session.source_work, acquired
        try:
            active_scope = session._reference_scopes.get(url, scope)
            parent_hops = session._reference_hops.get(url, 0)
            if depth > active_scope.max_depth:
                raise GhimeraRefused(
                    RefusalCode.OUT_OF_SCOPE,
                    f"link depth {depth} exceeds max_depth={active_scope.max_depth}",
                )
            if not active_scope.permits(url):
                raise GhimeraRefused(
                    RefusalCode.OUT_OF_SCOPE, "host, port or content scope does not permit this URL"
                )
            if acquired is not None:
                if work is None:
                    raise ValueError("acquired source lost original store")
                original = work.acquired_operation(acquired)
                if (
                    not isinstance(original.request, SourceRequest)
                    or original.request.model_dump()
                    != session.source_coordinates(scope, url, depth).model_dump()
                ):
                    raise ValueError("acquired source changed original coordinates")
                token, page = acquired, original.page
                if page is None:
                    raise ValueError("acquired source lost original bytes")
            else:
                if work is not None:
                    token = work.begin(
                        SourceRequest(
                            url=url,
                            scope=active_scope,
                            depth=depth,
                            reference_hops=parent_hops,
                            reference_origin=session.reference_origin(url),
                        ),
                        ledger.next_sequence,
                    )
                page = await self._fetcher.fetch(url, active_scope, spend, ledger)
                if acquisition is not None:
                    if token is None:
                        raise ValueError("acquisition cursor requires native source work")
                    acquisition.append((token, page))
                    return None
                if work is not None and token is not None:
                    work.acquired(token, page)
            if parent_hops:
                session._reference_hops[page.final_url] = parent_hops
                session._reference_origins[page.final_url] = session._reference_origins[url]
            if work is not None and token is not None:
                work.processing(token)
            result = await self._process_page(session, page, url, depth, active_scope, parent_hops)
            if work is not None and token is not None:
                if completion is None:
                    work.processed(token, result, ledger.next_sequence)
                else:
                    completion(token, result)
        except asyncio.CancelledError:
            ledger.append(
                LedgerRow(
                    sequence=ledger.next_sequence,
                    event="refusal",
                    url=url,
                    refusal=RefusalCode.EXTRACTION_FAILED,
                    reason="source_processing_cancelled",
                )
            )
            if work is not None and token is not None:
                work.refused(
                    token, "source_processing_cancelled", ledger.next_sequence, cancelled=True
                )
            elif work is not None:
                session.discard_source(scope, url, depth, "source_processing_cancelled")
            raise
        except (GhimeraRefused, TimeoutError) as exc:
            if isinstance(exc, ExtractionFailure):
                self._record_parse_attempts(ledger, exc.attempts)
            code = exc.code if isinstance(exc, GhimeraRefused) else RefusalCode.BOUND_EXCEEDED
            if code in {RefusalCode.GRAPH_CONTRACT, RefusalCode.GRAPH_SINK_FAILED}:
                raise
            ledger.append(
                LedgerRow(
                    sequence=ledger.next_sequence,
                    event="refusal",
                    url=url,
                    refusal=code,
                    reason=code.value,
                    detail=exc.detail
                    if isinstance(exc, GhimeraRefused)
                    else "a page-level deadline expired before this source completed",
                )
            )
            if work is not None and token is not None:
                work.refused(token, code.value, ledger.next_sequence)
            elif work is not None:
                session.discard_source(scope, url, depth, code.value)
            # There are no run ceilings. A page's own input bound (a reader
            # deadline, one oversized response) refuses that page only.
            # A model or encoder that stays unavailable after its bounded retries
            # refuses this page only; the round continues with the other sources.
            if isinstance(exc, SemanticRecoveryStopped) or code == RefusalCode.ADAPTER_CONTRACT:
                session.failure_detail = f"{code.value} at {url}: " + (
                    exc.detail if isinstance(exc, GhimeraRefused) else "deadline passed"
                )
                return "failed"
        return None

    async def _collect_parallel(
        self,
        session: CollectionSession,
        scope: Scope,
        seeds: tuple[str, ...],
        *,
        fetch_limit: int | None,
        allow_grade: bool,
    ) -> CollectionStop:
        policy = self._config.execution
        if policy is None or session._closed or session.spend.config != self._config:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        if fetch_limit is not None and fetch_limit <= 0:
            raise ValueError("collection quantum must be positive")
        spend, frontier, visited = session.spend, session._frontier, session._visited
        for seed in seeds:
            if seed not in visited:
                session.queue_source(scope, seed, 0, -1.0)
        start = spend.fetches
        sources: dict[asyncio.Task[CollectionStop | None], int] = {}
        source_requests: dict[asyncio.Task[CollectionStop | None], tuple[str, int]] = {}
        grade: asyncio.Task[CollectionStop | None] | None = None
        graded_documents: int | None = None
        admitted = 0
        halt: CollectionStop | None = None
        try:
            while True:
                # Never infer saturation from pages still being processed.
                window_due = spend.page_fetches - session._window_start >= (
                    self._config.saturation_window
                )
                draining_window = window_due and session._window_new < (
                    self._config.saturation_min_new
                )
                if window_due and not draining_window:
                    session._window_start, session._window_new = spend.page_fetches, 0
                if draining_window and not sources:
                    return "saturated"
                if (
                    halt is None
                    and fetch_limit is not None
                    and spend.fetches - start >= fetch_limit
                ):
                    halt = "round_limit"
                while frontier and len(sources) < policy.active_sources and halt is None:
                    if draining_window or (
                        fetch_limit is not None
                        and spend.fetches - start + len(sources) >= fetch_limit
                    ):
                        break
                    _, url, depth = heapq.heappop(frontier)
                    if url in visited:
                        session.discard_source(scope, url, depth, "already_visited")
                        continue
                    # Reserve identity before the task's first await. Discovered
                    # links cannot dispatch a second copy of an in-flight URL.
                    visited.add(url)
                    task = asyncio.create_task(self._collect_source(session, scope, url, depth))
                    sources[task] = admitted
                    source_requests[task] = (url, depth)
                    admitted += 1
                if (
                    grade is None
                    and allow_grade
                    and (
                        spend.fetches - session._last_grade >= self._config.grade_interval
                        or (
                            not frontier
                            and not sources
                            and graded_documents is not None
                            and len(session.documents) > graded_documents
                        )
                    )
                ):
                    # The immutable accepted-document prefix is graded while
                    # independent source tasks continue, not after a full drain.
                    grade = asyncio.create_task(
                        self._grade_prefix(session, session.documents, spend.fetches)
                    )
                    graded_documents = len(session.documents)
                tasks = set(sources)
                if grade is not None:
                    tasks.add(grade)
                if not tasks:
                    return halt or "frontier_empty"
                done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
                decision: CollectionStop | None = None
                for task in sorted(done, key=lambda item: sources.get(item, -1)):
                    result = task.result()
                    if task is grade:
                        grade = None
                    else:
                        del sources[task]
                        del source_requests[task]
                    if result == "failed":
                        decision = result
                    elif result == "goal_satisfied" and decision is None:
                        decision = result
                if decision is not None:
                    return decision
        finally:
            # Cancellation/early satisfaction never leaves fetch/model/parser
            # work detached from this run. Owners record actual spent work and
            # finish shielded graph acknowledgements before we return.
            pending = set(sources)
            if grade is not None:
                pending.add(grade)
            for task in pending:
                if not task.done():
                    task.cancel()
            if pending:
                tasks_to_drain = tuple(pending)
                outcomes = await asyncio.gather(*tasks_to_drain, return_exceptions=True)
                for task, outcome in zip(tasks_to_drain, outcomes, strict=True):
                    if isinstance(outcome, asyncio.CancelledError) and task in source_requests:
                        url, depth = source_requests[task]
                        # A task cancelled before its first instruction never
                        # entered _collect_source's cancellation handler.
                        session.discard_source(scope, url, depth, "scheduler_cancelled")
                for outcome in outcomes:
                    if isinstance(outcome, Exception):
                        # A concurrent storage/contract failure cannot disappear
                        # behind another task's goal-satisfied observation.
                        raise outcome

    async def _grade_prefix(
        self, session: CollectionSession, documents: tuple[Document, ...], fetches: int
    ) -> CollectionStop | None:
        spend, ledger = session.spend, session.ledger
        reserved = False

        try:
            async with session._slots.slot("judge"):
                invocation = ModelInvocation(
                    spend,
                    ledger,
                    phase="grade",
                    model=self._judge.model,
                    request=port_input(spend, session.goal, *documents),
                )
                reserved = True
                grade = await invocation.invoke(
                    lambda: self._judge.grade(session.goal, documents),
                    record_output,
                )
        except asyncio.CancelledError as exc:
            if reserved:
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="grade",
                        refusal=RefusalCode.MODEL_UNAVAILABLE,
                        model=self._judge.model,
                        model_call=exc.model_call if isinstance(exc, ModelCancelled) else None,
                        reason="served_grade_cancelled",
                    )
                )
            raise asyncio.CancelledError from None
        except (GhimeraRefused, TimeoutError) as exc:
            code = exc.code if isinstance(exc, GhimeraRefused) else RefusalCode.BOUND_EXCEEDED
            if reserved:
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="grade",
                        refusal=code,
                        model=self._judge.model,
                        model_call=exc.model_call if isinstance(exc, ModelFailure) else None,
                        reason="served_grade_failed",
                    )
                )
            # A grade that cannot be had (outage, input bound) is skipped;
            # collection continues. Only a broken contract fails the run.
            if code in CONTRACT_FAILURES:
                session.failure_detail = (
                    f"served grade {code.value}: "
                    f"{exc.detail if isinstance(exc, GhimeraRefused) else 'deadline passed'}"
                )
                return "failed"
            return None
        ledger.append(
            LedgerRow(
                sequence=ledger.next_sequence,
                event="grade",
                model=self._judge.model,
                model_call=grade.model_call,
                reason=f"{grade.satisfied}: {grade.reason}",
            )
        )
        session._last_grade = fetches
        if grade.satisfied and grade.confidence >= self._config.grade_threshold:
            return "goal_satisfied"
        return None

    async def _process_page(
        self,
        session: CollectionSession,
        page: Page,
        url: str,
        depth: int,
        active_scope: Scope | None,
        parent_hops: int,
    ) -> Document | None:
        policy = self._config.research_recovery
        if policy is None or policy.source_processing is None:
            return await self._consume_page(session, page, url, depth, active_scope, parent_hops)
        if (
            session.source_work is None
            or not session._operating
            or not session._driving
            or session._processing is not None
        ):
            raise ValueError("source processing requires one original serial native driver")
        owner = SourceProcessingWork(
            session.source_work, session.ledger, resumed=session._processing_read is not None
        )
        operation = session.source_work.processing_operation(owner.cursor)
        request = operation.request
        if (
            operation.page != page
            or request.url != url
            or (
                isinstance(request, SourceRequest)
                and (
                    request.depth != depth
                    or request.reference_hops != parent_hops
                    or request.scope != active_scope
                )
            )
        ):
            raise ValueError("processing changed the original Page/source coordinates")
        session._processing = owner
        session._processing_read = None
        try:
            with (
                session.graph.source_commits(owner.graph_commit)
                if session.graph is not None
                else nullcontext()
            ):
                if (
                    not owner.resumed
                    and owner.cursor.original.phase == "initial_local"
                    and session.graph is not None
                ):
                    await session.graph.discovered(page.url, session.graph.intent_id)
                return await self._consume_page(
                    session, page, url, depth, active_scope, parent_hops
                )
        finally:
            session._processing = None

    async def _consume_page(
        self,
        session: CollectionSession,
        page: Page,
        url: str,
        depth: int,
        active_scope: Scope | None,
        parent_hops: int,
    ) -> Document | None:
        """One extraction/scoring/verdict/identity owner for web and local snapshots."""
        goal, spend, ledger, graph = session.goal, session.spend, session.ledger, session.graph
        documents, visited = session._documents, session._visited
        candidate = None
        processing = session._processing
        retained = (
            processing.cursor.extracted if processing is not None and processing.resumed else None
        )
        extraction_started = self._clock()
        async with session._slots.slot("extraction"):
            try:
                extracted = (
                    retained
                    if retained is not None
                    else await self._pdf_transcription.extract(
                        page, native=self._extractor, spend=spend, ledger=ledger
                    )
                    if retained is not None or self._pdf_transcription is not None
                    else await self._extractor.extract(page)
                )
            except ExtractionCancelled as exc:
                self._record_parse_attempts(ledger, exc.attempts)
                # Preserve asyncio.timeout's exact CancelledError contract.
                raise asyncio.CancelledError from None
            except GhimeraRefused as exc:
                # No text at all could be read: the page is refused, its fetched
                # bytes are kept under the run so nothing is thrown away.
                if exc.code != RefusalCode.CONTENT_TYPE_UNWANTED:
                    archived = self._archive_refused(session, page)
                    if archived is not None:
                        exc.detail = refusal_detail(
                            f"{exc.detail}; fetched bytes kept as {archived}"
                        )
                raise
        if retained is None and extracted.extraction is not None:
            self._record_parse_attempts(ledger, extracted.extraction.attempts)
            fallback = extracted.extraction
            if fallback.tier == "fallback_plain" and fallback.fallback_refusal is not None:
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="policy",
                        url=page.final_url,
                        refusal=None,
                        reason="extraction_fallback_plain",
                        detail=refusal_detail(
                            f"rich tier refused {fallback.fallback_refusal.value}: "
                            f"{fallback.fallback_detail or 'no detail'}; kept as plain body text"
                        ),
                    )
                )
        if retained is None and (
            extracted.extraction is not None
            or extracted.document_parse is not None
            or extracted.source_feed is not None
        ):
            ledger.append(
                LedgerRow(
                    sequence=ledger.next_sequence,
                    event="extraction",
                    url=page.final_url,
                    extraction=extracted.extraction,
                    document_parse=extracted.document_parse,
                    source_feed=extracted.source_feed,
                    reason=extracted.source_feed.parser_revision
                    if extracted.source_feed is not None
                    else self._extractor.revision,
                    latency_seconds=max(0.0, self._clock() - extraction_started),
                )
            )
            if extracted.extraction is not None:
                health = extracted.extraction.locator_health
                if health is not None and health.generic_only:
                    ledger.append(
                        LedgerRow(
                            sequence=ledger.next_sequence,
                            event="policy",
                            url=page.final_url,
                            extraction=extracted.extraction,
                            reason="locator_drift: publisher uses generic extraction",
                        )
                    )
        if processing is not None and retained is None:
            processing.save("parsed", extracted=extracted)
        document_node_id = None
        if graph is not None and self._visuals is None:
            document_node_id = await graph.document(
                page.final_url,
                page.body,
                extracted.text,
                self._extraction_revision(extracted),
                transport=page.transport,
                local_input=page.local_input,
                human_browser=page.human_browser,
                source_refresh=page.source_refresh,
                pdf_reading=extracted.pdf_transcription.graph_reading()
                if extracted.pdf_transcription is not None
                else None,
            )
        # Score native evidence before the judge. Similarity guides the frontier,
        # but never replaces a document verdict or factual source evidence.
        async with session._slots.slot("scoring"):
            if processing is not None and processing.cursor.ranked is not None:
                ranked = processing.cursor.ranked
            elif (
                processing is not None
                and processing.resumed
                and processing.cursor.stage == "scoring"
            ):
                from ghimera.semantic_scoring import EmbeddingScorer

                if not isinstance(self._scorer, EmbeddingScorer):
                    raise ValueError("RUN score recovery requires its native scorer")
                ranked = await self._scorer.resume_score(
                    goal,
                    extracted,
                    spend,
                    ledger,
                    original_start=len(processing.cursor.prefix_sha256),
                )
                processing.save("scored", ranked=ranked)
            else:
                if processing is not None:
                    processing.save("scoring")
                ranked = await self._scorer.score(goal, extracted, spend, ledger)
                if processing is not None:
                    processing.save("scored", ranked=ranked)
        verdict = None
        disposition = "hold"
        for second_look in (False, True):
            recorded = (
                (
                    processing.cursor.second_verdict
                    if second_look
                    else processing.cursor.first_verdict
                )
                if processing is not None
                else None
            )
            if recorded is not None and processing is not None:
                verdict = recorded
                disposition = (
                    processing.cursor.second_disposition
                    if second_look
                    else processing.cursor.first_disposition
                ) or "hold"
            else:
                try:
                    verdict, disposition = await self._document_verdict(
                        session,
                        extracted,
                        page.final_url if spend.config.document_judgment else url,
                        second_look,
                        source_sha256=hashlib.sha256(page.body).hexdigest(),
                    )
                except GhimeraRefused as exc:
                    if exc.code in CONTRACT_FAILURES and not exc.served_judge_failed:
                        raise
                    # The judge guides; it never discards. A failed or unavailable
                    # judge leaves the page kept as "unjudged" and the round goes on;
                    # the refusal row stays in the ledger.
                    verdict, disposition = unjudged(extracted, exc)
                if processing is not None:
                    processing.save(
                        "judged" if disposition != "hold" or second_look else "scored",
                        verdict=verdict,
                        disposition=disposition,
                        second_look=second_look,
                    )
            if disposition != "hold":
                break
        if processing is not None:
            processing.save("consuming")
        if verdict is not None:
            kept = self._kept_reading(session, verdict, disposition, page.final_url, url)
            if kept is not verdict:
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="policy",
                        url=page.final_url,
                        reason=f"reading_kept: {kept.grade}: {kept.reason}"[:4000],
                    )
                )
            verdict, disposition = kept, "accept"
        if verdict is not None and disposition == "accept":
            digest = hashlib.sha256(page.body).hexdigest()
            images: tuple[ImageEvidence, ...] = ()
            if (
                self._visuals is not None
                and active_scope is not None
                and not page.body.startswith(b"%PDF-")
            ):
                async with session._slots.slot("visual"):
                    images = await self._visuals.collect(
                        goal=goal,
                        parent=page,
                        scope=active_scope,
                        fetcher=self._fetcher,
                        spend=spend,
                        ledger=ledger,
                        language_hint=extracted.language,
                    )
            candidate = Document(
                url=page.final_url,
                sha256=digest,
                raw=page.body,
                extracted=extracted,
                verdict=verdict,
                transport=page.transport,
                rendered=page.rendered,
                source_session=page.source_session,
                source_refresh=page.source_refresh,
                challenge_use=page.challenge_use,
                local_input=page.local_input,
                human_browser=page.human_browser,
                images=images,
            )
            if self._visuals is not None and page.body.startswith(b"%PDF-"):
                async with session._slots.slot("visual"):
                    images = await self._visuals.collect_pdf(
                        goal=goal,
                        document=candidate,
                        spend=spend,
                        ledger=ledger,
                        language_hint=extracted.language,
                    )
                candidate = candidate.model_copy(update={"images": images})
            if graph is not None and document_node_id is None:
                document_node_id = await graph.document(
                    page.final_url,
                    page.body,
                    extracted.text,
                    self._extraction_revision(extracted),
                    transport=page.transport,
                    local_input=page.local_input,
                    human_browser=page.human_browser,
                    source_refresh=page.source_refresh,
                    pdf_reading=extracted.pdf_transcription.graph_reading()
                    if extracted.pdf_transcription is not None
                    else None,
                    visual_readings=graph_visual_readings(images),
                )
                if graph.visual_projection is not None:
                    await project_visuals(graph, document_node_id, graph.visual_projection)
            content = session._content
            matched = content.match(candidate) if content is not None else None
            drift = content.drift(candidate) if content is not None else None
            if drift is not None:
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="content_drift",
                        url=page.final_url,
                        reason=drift.reason,
                        content_drift=drift,
                    )
                )
            representative = matched.representative_sha256 if matched is not None else digest
            if representative in documents:
                original = documents[representative]
                occurrences = original.occurrences
                if (
                    matched is not None
                    and (candidate.url, digest) != (original.url, original.sha256)
                    and not any(
                        (item.url, item.sha256) == (candidate.url, digest) for item in occurrences
                    )
                ):
                    occurrence = DuplicateOccurrence.model_validate(
                        dict(
                            candidate.model_dump(exclude={"duplicate_urls", "occurrences"}),
                            dedup=matched.model_dump(by_alias=True),
                        )
                    )
                    occurrences += (occurrence,)
                urls = tuple(
                    dict.fromkeys(
                        original.duplicate_urls
                        + ((page.final_url,) if page.final_url != original.url else ())
                    )
                )
                documents[representative] = Document.model_validate(
                    dict(original.model_dump(), duplicate_urls=urls, occurrences=occurrences)
                )
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event="duplicate",
                        url=candidate.url,
                        reason=matched.reason if matched is not None else "content_sha256",
                        dedup=matched,
                    )
                )
            else:
                if content is not None:
                    content.add(candidate)
                documents[digest] = candidate
                session._window_new += 1
            if content is not None:
                content.observe(candidate)
            if self._semantics is not None:
                if graph is None or document_node_id is None:
                    raise GhimeraRefused(RefusalCode.SEMANTIC_EXTRACTION_FAILED)
                lock = session._semantic_locks.setdefault(document_node_id, asyncio.Lock())
                async with lock:
                    if document_node_id not in session._semantic_sources:
                        async with session._slots.slot("semantic"):
                            await self._semantics.extract(
                                goal.text, candidate, document_node_id, graph, spend, ledger
                            )
                        session._semantic_sources.add(document_node_id)
            reference_policy = self._config.references
            if (
                reference_policy is not None
                and active_scope is not None
                and candidate in session.evidence_documents
                # A page read as unrelated is kept, but its citations do not steer.
                and verdict.grade != "unrelated"
            ):
                by_target = {item.target_url: item for item in extracted.references}
                reference_links = tuple(link for link in ranked if link.url in by_target)
                for link in reference_links[: reference_policy.max_candidates_per_parent]:
                    await self.queue_reference(
                        session,
                        candidate,
                        by_target[link.url],
                        link,
                        active_scope,
                        parent_hops,
                        origin_url=session.reference_origin(url),
                    )
        if graph is not None and document_node_id is None:
            document_node_id = await graph.document(
                page.final_url,
                page.body,
                extracted.text,
                self._extraction_revision(extracted),
                transport=page.transport,
                local_input=page.local_input,
                human_browser=page.human_browser,
                source_refresh=page.source_refresh,
                pdf_reading=extracted.pdf_transcription.graph_reading()
                if extracted.pdf_transcription is not None
                else None,
            )
        reference_targets = {item.target_url for item in extracted.references}
        queued: set[str] = set()
        for link in ranked[: self._config.max_links_per_page]:
            if link.url in reference_targets:
                continue
            if (
                active_scope is not None
                and link.score >= self._config.min_link_score
                and link.url not in visited
            ):
                queued.add(link.url)
                if graph is not None and document_node_id is not None:
                    await graph.discovered(link.url, document_node_id)
                if parent_hops:
                    session._reference_scopes.setdefault(link.url, active_scope)
                    session._reference_hops.setdefault(link.url, parent_hops)
                    session._reference_origins.setdefault(
                        link.url, session._reference_origins.get(url, url)
                    )
                session.queue_source(active_scope, link.url, depth + 1, -link.score)
        if verdict is not None:
            self._follow_leads(
                session,
                extracted,
                verdict,
                active_scope,
                depth,
                skip=queued | reference_targets | visited,
            )
        return candidate

    @staticmethod
    def _kept_reading(
        session: CollectionSession,
        verdict: Verdict,
        disposition: str,
        final_url: str,
        url: str,
    ) -> Verdict:
        """The reading a KEPT page carries: decision accept, with its grade beside it.

        The model's own reply stays verbatim in the ledger's verdict row and ACK; this
        copy only changes when the client kept a page the model graded differently.
        """
        if verdict.relevance == "unjudged":
            return verdict
        judged = tuple(
            row.document_judgment
            for row in session.ledger.snapshot()
            if row.event == "verdict"
            and row.refusal is None
            and row.document_judgment is not None
            and row.url in {final_url, url}
            and row.reason == f"{verdict.decision}: {verdict.reason}"
        )
        evidence = judged[-1] if judged else None
        if evidence is not None and evidence.reason in {
            "similarity_floor",
            "undecided_after_second_look",
            "unrelated_kept",
        }:
            relevance = evidence.client_relevance or "background"
            note = {
                "similarity_floor": (
                    f"kept by similarity floor {evidence.keep_at_or_above} at "
                    f"{evidence.document_cosine}"
                ),
                "undecided_after_second_look": "undecided after the second look",
                "unrelated_kept": "graded unrelated; kept, not used for answers",
            }[evidence.reason]
        elif verdict.decision == "hold" or disposition == "hold":
            relevance, note = "background", "undecided after the second look"
        elif verdict.decision == "reject":
            relevance, note = "unrelated", "graded unrelated; kept, not used for answers"
        else:
            return verdict
        return verdict.model_copy(
            update={
                "decision": "accept",
                "relevance": relevance,
                "reason": f"{note} (model said: {verdict.decision}: {verdict.reason})",
            }
        )

    def _follow_leads(
        self,
        session: CollectionSession,
        extracted: Extracted,
        verdict: Verdict,
        scope: Scope | None,
        depth: int,
        *,
        skip: set[str],
    ) -> None:
        """Queue the reading's link leads that really appear on the page.

        A link the model names but the page does not carry is never fetched; the
        frontier already holds every link the scorer queued, so those are skipped.
        """
        if scope is None or not verdict.follow:
            return
        on_page = {link.url for link in extracted.links}
        for lead in verdict.follow:
            if lead.kind != "link" or lead.value not in on_page or lead.value in skip:
                continue
            skip.add(lead.value)
            session.queue_source(scope, lead.value, depth + 1, -1.0)
            session.followed_leads.append(lead.value)

    async def _document_verdict(
        self,
        session: CollectionSession,
        extracted: Extracted,
        url: str,
        second_look: bool,
        *,
        source_sha256: str | None = None,
    ) -> tuple[Verdict, Literal["accept", "reject", "hold"]]:
        spend, ledger = session.spend, session.ledger
        policy = spend.config.document_judgment
        context = None
        context_sequence = None
        document_cosine: float | None = None
        questions = session.reading_questions
        asked = (
            {"questions": [item.model_dump(mode="json") for item in questions]} if questions else {}
        )
        if policy is not None:
            if not isinstance(self._judge, ScoredDocumentJudge) or source_sha256 is None:
                raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
            from ghimera.judgment_validation import validate_scoring_readings
            from ghimera.scoring_validation import validate_reference_rows

            rows = ledger.snapshot()
            try:
                validate_reference_rows(spend.config, session.goal.text, rows)
                validate_scoring_readings(spend.config, rows)
                matching = tuple(
                    row
                    for row in rows
                    if row.scoring_source is not None
                    and (row.scoring_source.source_url, row.scoring_source.source_sha256)
                    == (url, source_sha256)
                )
                if not matching or spend.config.models is None:
                    raise ValueError("no exact original source-bound scoring observation")
                similarity = matching[-1].similarity
                document_cosine = similarity.document_cosine if similarity is not None else None
                context = select_scored_windows(
                    source_url=url,
                    source_sha256=source_sha256,
                    extracted=extracted,
                    goal_text=session.goal.text,
                    scoring_row=matching[-1],
                    rows=rows,
                    max_windows=policy.max_windows,
                    max_chars=policy.expanded_look_max_chars
                    if second_look
                    else policy.first_look_max_chars,
                    window_chars=spend.config.models.judge.context.window_chars,
                    padding_chars=policy.padding_chars,
                )
            except ValueError:
                raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT) from None
        request = (
            port_input(spend, session.goal, extracted, second_look=second_look, **asked)
            if context is None
            else (
                port_input(
                    spend, session.goal, extracted, context, second_look=second_look, **asked
                )
            )
        )
        judge_method = (
            self._judge.scored_document
            if isinstance(self._judge, ScoredDocumentJudge) and context is not None
            else self._judge.document
        )
        # A judge port that predates readings keeps its original signature.
        judge_questions = (
            {"questions": questions} if questions and accepts_questions(judge_method) else {}
        )
        processing = session._processing
        stage = "second_verdict" if second_look else "first_verdict"
        pending = processing is not None and processing.resumed and processing.cursor.stage == stage
        original_sequence = (
            processing.cursor.model_sequence if pending and processing is not None else None
        )
        if (
            pending
            and processing is not None
            and processing.cursor.model_request_sha256 != hashlib.sha256(request).hexdigest()
        ):
            raise ValueError("saved verdict changed original logical request")
        async with session._slots.slot("judge"):
            if pending and context is not None and original_sequence is not None:
                context_sequence = original_sequence - 1
                reserved = ledger.snapshot()[context_sequence].judgment_context
                if (
                    reserved is None
                    or reserved.context != context
                    or reserved.second_look != second_look
                    or reserved.input_sha256 != hashlib.sha256(request).hexdigest()
                ):
                    raise ValueError("saved verdict changed original context reservation")
            elif context is not None and policy is not None:
                context_sequence = ledger.next_sequence
                ledger.append(
                    LedgerRow(
                        sequence=context_sequence,
                        event="judgment_context",
                        url=url,
                        reason="scored_native_context_before_model_intent",
                        judgment_context=JudgmentContextReservation(
                            schema="ghimera.judgment-context-reservation/1",
                            context=context,
                            policy_sha256=policy.content_digest(),
                            second_look=second_look,
                            input_sha256=hashlib.sha256(request).hexdigest(),
                            input_bytes=len(request),
                        ),
                    )
                )
            intent_sequence = (
                original_sequence if original_sequence is not None else ledger.next_sequence
            )
            replay_sequence = (
                original_sequence
                if original_sequence is not None and original_sequence < ledger.next_sequence
                else None
            )
            if processing is not None and not pending:
                processing.save(
                    "second_verdict" if second_look else "first_verdict",
                    model_sequence=intent_sequence,
                    request=request,
                )

            async def judge_once() -> Verdict:
                invocation = ModelInvocation(
                    spend,
                    ledger,
                    phase="verdict",
                    model=self._judge.model,
                    url=url,
                    request=request,
                    replay_intent_sequence=replay_sequence,
                )
                try:
                    verdict = (
                        invocation.replay(lambda stored: Verdict.model_validate_json(stored.body()))
                        if replay_sequence is not None
                        else await invocation.invoke(
                            lambda: (
                                self._judge.scored_document(
                                    session.goal,
                                    extracted,
                                    context,
                                    second_look=second_look,
                                    **judge_questions,
                                )
                                if isinstance(self._judge, ScoredDocumentJudge)
                                and context is not None
                                else self._judge.document(
                                    session.goal,
                                    extracted,
                                    second_look=second_look,
                                    **judge_questions,
                                )
                            ),
                            record_output,
                        )
                    )
                except asyncio.CancelledError as exc:
                    ledger.append(
                        LedgerRow(
                            sequence=ledger.next_sequence,
                            event="verdict",
                            url=url,
                            refusal=RefusalCode.MODEL_UNAVAILABLE,
                            model=self._judge.model,
                            model_call=exc.model_call if isinstance(exc, ModelCancelled) else None,
                            reason="served_judge_cancelled",
                        )
                    )
                    raise asyncio.CancelledError from None
                except (GhimeraRefused, TimeoutError) as exc:
                    code = (
                        exc.code if isinstance(exc, GhimeraRefused) else RefusalCode.BOUND_EXCEEDED
                    )
                    ledger.append(
                        LedgerRow(
                            sequence=ledger.next_sequence,
                            event="verdict",
                            url=url,
                            refusal=code,
                            model=self._judge.model,
                            model_call=exc.model_call if isinstance(exc, ModelFailure) else None,
                            reason="served_judge_failed",
                            detail=exc.detail if isinstance(exc, GhimeraRefused) else None,
                        )
                    )
                    refused = GhimeraRefused(
                        code, exc.detail if isinstance(exc, GhimeraRefused) else None
                    )
                    # Preserve a transient service refusal so a legacy verdict can retry.
                    refused.transient = isinstance(exc, GhimeraRefused) and exc.transient
                    refused.served_judge_failed = True
                    raise refused from None
                return verdict

            if (
                context is None
                and processing is None
                and replay_sequence is None
                and self._config.model_work is None
            ):
                # Each try is its own accounted verdict call; durable model-work
                # recipes keep their exact single intent and are never retried here.
                verdict = await retry_transient(self._config.model_retry, judge_once)
            else:
                verdict = await judge_once()
            judgment = None
            # A reading never drops a page: it is read (accept) or asks for the
            # wider second look (hold). A legacy "reject" is kept as unrelated.
            disposition: Literal["accept", "reject", "hold"] = (
                "hold" if verdict.decision == "hold" else "accept"
            )
            if context is not None and policy is not None and context_sequence is not None:
                acknowledged = tuple(
                    row
                    for row in ledger.snapshot()
                    if row.model_ack is not None
                    and row.model_ack.intent_sequence == intent_sequence
                )
                if len(acknowledged) != 1 or acknowledged[0].model_ack is None:
                    raise RuntimeError("scored judgment lost its native acknowledged result")
                floor = policy.effective_keep_at_or_above
                disposition, client_relevance, reading_reason = reading_disposition(
                    verdict.decision,
                    verdict.relevance,
                    omitted_chars=context.omitted_chars,
                    second_look=second_look,
                    document_cosine=document_cosine,
                    keep_at_or_above=floor,
                )
                judgment = DocumentJudgmentEvidence(
                    schema="ghimera.document-judgment-evidence/1",
                    policy_sha256=policy.content_digest(),
                    context=context,
                    context_sequence=context_sequence,
                    second_look=second_look,
                    intent_sequence=intent_sequence,
                    ack_sequence=acknowledged[0].sequence,
                    output_sha256=hashlib.sha256(record_output(verdict)).hexdigest(),
                    original_model_decision=verdict.decision,
                    original_relevance=verdict.relevance,
                    client_disposition=disposition,
                    client_relevance=client_relevance,
                    document_cosine=document_cosine,
                    keep_at_or_above=floor,
                    reason=reading_reason,
                )
            ledger.append(
                LedgerRow(
                    sequence=ledger.next_sequence,
                    event="verdict",
                    model=self._judge.model,
                    model_call=verdict.model_call,
                    document_judgment=judgment,
                    url=url,
                    reason=f"{verdict.decision}: {verdict.reason}",
                )
            )
        return verdict, disposition

    def _record_parse_attempts(
        self, ledger: Ledger, attempts: tuple[HtmlExtractionAttempt, ...]
    ) -> None:
        for attempt in attempts:
            ledger.append(
                LedgerRow(
                    sequence=ledger.next_sequence,
                    event="extraction_attempt",
                    url=attempt.source_url,
                    refusal=attempt.refusal,
                    latency_seconds=attempt.latency_seconds,
                    extraction_attempt=attempt,
                    reason=f"{attempt.phase}: {attempt.outcome}",
                )
            )

    async def score_discovery(
        self,
        session: CollectionSession,
        source: Document,
        links: tuple[LinkCandidate, ...],
    ) -> tuple[LinkCandidate, ...]:
        """Use native source context with provider-observed candidates, not invented URLs."""
        if (
            session._closed
            or session.spend.config != self._config
            or (source not in session.evidence_documents)
        ):
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        document = source.extracted.model_validate(
            dict(
                source.extracted.model_dump(),
                links=links,
                references=(),
            )
        )
        return await self._scorer.score(session.goal, document, session.spend, session.ledger)

    async def queue_reference(
        self,
        session: CollectionSession,
        source: Document,
        proof: DocumentReference | SearchReference,
        link: LinkCandidate,
        scope: Scope,
        parent_hops: int,
        *,
        origin_url: str | None = None,
    ) -> bool:
        if session._closed or session.spend.config != self._config:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        if source not in session.evidence_documents or (link.url, link.anchor) != (
            proof.target_url,
            proof.anchor,
        ):
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        selected = session._reference_book.consider(
            source,
            proof,
            link,
            scope,
            parent_hops,
            session._visited,
            session.ledger,
            origin_url,
        )
        if selected is None:
            return False
        session._reference_scopes[link.url] = selected
        session._reference_hops[link.url] = parent_hops + 1
        session._reference_origins[link.url] = link.url
        session.queue_source(selected, link.url, 0, -link.score)
        if session.graph is not None:
            graph = session.graph
            parent = await graph.document(
                source.url,
                source.raw,
                source.extracted.text,
                self._extraction_revision(source.extracted),
                transport=source.transport,
                local_input=source.local_input,
                human_browser=source.human_browser,
                source_refresh=source.source_refresh,
                pdf_reading=source.extracted.pdf_transcription.graph_reading()
                if source.extracted.pdf_transcription is not None
                else None,
                visual_readings=graph_visual_readings(source.images),
            )
            await graph.discovered(link.url, parent)
        return True

    async def admit_retained(self, session: CollectionSession, original: RetainedOriginal) -> None:
        """Reuse the current graph/stage/spend, never replay old source or model work."""
        from ghimera.retained_graph import validate_original

        original = RetainedOriginal.model_validate(original.model_dump())
        validate_original(self._config, original)
        graph = session.graph
        if (
            session._closed
            or session._operating
            or session.spend.config != self._config
            or graph is None
        ):
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        key = original.origin.document_sha256
        if key in session._retained_sources:
            if session._retained_sources[key] != original:
                raise GhimeraRefused(RefusalCode.GRAPH_CONTRACT)
            return
        policy = self._config.research.retained_evidence if self._config.research else None
        if policy is None:
            raise GhimeraRefused(
                RefusalCode.ADAPTER_CONTRACT, "retained evidence is not configured"
            )
        if len(session._retained_sources) >= policy.max_source_documents:
            raise BoundExceeded(
                "retained_evidence.max_source_documents",
                len(session._retained_sources) + 1,
                policy.max_source_documents,
            )
        snapshot_bytes = sum(
            len(item.document.model_dump_json().encode())
            for item in (*session._retained_sources.values(), original)
        )
        if snapshot_bytes > policy.max_snapshot_bytes:
            raise BoundExceeded(
                "retained_evidence.max_snapshot_bytes", snapshot_bytes, policy.max_snapshot_bytes
            )
        with session.operation():
            work, token = session.source_work, None
            if work is not None:
                token = work.capture_retained(original, session.ledger.next_sequence)
                work.processing(token)
            try:
                await self._project_retained(session, original)
            except (GhimeraRefused, TimeoutError, asyncio.CancelledError) as exc:
                code = (
                    exc.code
                    if isinstance(exc, GhimeraRefused)
                    else RefusalCode.BOUND_EXCEEDED
                    if isinstance(exc, TimeoutError)
                    else RefusalCode.SEMANTIC_EXTRACTION_FAILED
                )
                if (
                    work is not None
                    and token is not None
                    and key in session._retained_sources
                    and code not in {RefusalCode.GRAPH_CONTRACT, RefusalCode.GRAPH_SINK_FAILED}
                ):
                    work.refused(
                        token,
                        code.value,
                        session.ledger.next_sequence,
                        cancelled=isinstance(exc, asyncio.CancelledError),
                    )
                # A lost graph admission/projection acknowledgement remains unresolved.
                raise
            if work is not None and token is not None:
                work.completed_retained(token, session.ledger.next_sequence)

    async def _project_retained(
        self, session: CollectionSession, original: RetainedOriginal
    ) -> None:
        """Current graph/model work only; the historical capsule keeps its own calls."""
        graph = session.graph
        if graph is None:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        document = original.document
        reading = document.extracted.pdf_transcription
        document_id = await graph.document(
            document.url,
            document.raw,
            document.extracted.text,
            original.revision,
            transport=document.transport,
            local_input=document.local_input,
            human_browser=document.human_browser,
            source_refresh=document.source_refresh,
            pdf_reading=reading.graph_reading() if reading else None,
            retained_source=original.origin,
            visual_readings=graph_visual_readings(document.images),
        )
        if graph.visual_projection is not None:
            await project_visuals(graph, document_id, graph.visual_projection)
        session.ledger.append(
            LedgerRow(
                sequence=session.ledger.next_sequence,
                event="retained_source",
                url=document.url,
                reason="retained_original_admitted",
                retained_source=original.origin,
            )
        )
        session._retained_sources[original.origin.document_sha256] = original
        if self._semantics is not None:
            lock = session._semantic_locks.setdefault(document_id, asyncio.Lock())
            try:
                async with lock:
                    if document_id not in session._semantic_sources:
                        async with session._slots.slot("semantic"):
                            await self._semantics.extract(
                                session.goal.text,
                                document,
                                document_id,
                                graph,
                                session.spend,
                                session.ledger,
                                record_terminal_refusal=True,
                            )
                        session._semantic_sources.add(document_id)
            except (GhimeraRefused, TimeoutError, asyncio.CancelledError) as exc:
                code = (
                    exc.code
                    if isinstance(exc, GhimeraRefused)
                    else RefusalCode.BOUND_EXCEEDED
                    if isinstance(exc, TimeoutError)
                    else RefusalCode.SEMANTIC_EXTRACTION_FAILED
                )
                session.ledger.append(
                    LedgerRow(
                        sequence=session.ledger.next_sequence,
                        event="refusal",
                        url=document.url,
                        refusal=code,
                        reason="retained_semantics_refused",
                        retained_failure=original.origin,
                    )
                )
                if isinstance(exc, TimeoutError):
                    raise GhimeraRefused(code) from None
                raise

    def finish(self, session: CollectionSession, stop: StopReason) -> Harvest:
        if session._closed or session._operating or session.spend.config != self._config:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        if session.source_work is not None:
            session.source_work.assert_quiescent()
        from ghimera.query_work import validate_query_rows

        if validate_query_rows(self._config, session.ledger.snapshot()):
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        session._closed = True
        ledger = session.ledger
        ledger.append(
            LedgerRow(
                sequence=ledger.next_sequence,
                event="stop",
                reason=stop,
                detail=self._failure_detail(session) if stop == "failed" else None,
            )
        )
        harvest = self.snapshot(session, stop)
        ledger.finish(harvest)
        if session.source_work is not None:
            session.source_work.close()
        return harvest

    def _refused_archive(self, run_id: str | None) -> Path | None:
        journal = self._config.journal
        if journal is None or run_id is None:
            return None
        # A leading '.' is outside the run-id alphabet, so no store mistakes it for a run.
        return journal.directory / ".refused-pages" / run_id

    @staticmethod
    def _archive_refused(session: CollectionSession, page: Page) -> str | None:
        """Keep a refused page's fetched bytes under its run; never fail the run doing so."""
        root = session.refused_archive
        if root is None or not page.body:
            return None
        digest = hashlib.sha256(page.body).hexdigest()
        try:
            for directory in (root.parent, root):
                directory.mkdir(mode=0o700, exist_ok=True)
            target = root / digest
            if not target.exists():
                partial = root / (digest + ".partial")
                descriptor = os.open(partial, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
                with os.fdopen(descriptor, "wb") as stream:
                    stream.write(page.body)
                os.replace(partial, target)
        except OSError:
            return None
        return f".refused-pages/{root.name}/{digest}"

    @staticmethod
    def _failure_detail(session: CollectionSession) -> str:
        """What failed: the recorded cause, else the last refusal row's code and detail."""
        if session.failure_detail is not None:
            return refusal_detail(session.failure_detail)
        refused = next(
            (row for row in reversed(session.ledger.snapshot()) if row.refusal is not None), None
        )
        if refused is None or refused.refusal is None:
            return "failed without a recorded refusal row"
        return refusal_detail(
            f"{refused.refusal.value} at {refused.url or refused.event}: "
            f"{refused.detail or refused.reason}"
        )

    def _extraction_revision(self, extracted: Extracted) -> str:
        if extracted.source_feed is not None:
            return extracted.source_feed.parser_revision
        if extracted.pdf_transcription is not None:
            return f"{self._extractor.revision}+{PdfTranscriptionStage.revision}"
        return self._extractor.revision

    def snapshot(self, session: CollectionSession, stop: StopReason = "frontier_empty") -> Harvest:
        """Validated partial evidence; does not append stop or seal the journal."""
        if session._operating or not session.spend.quiescent:
            raise GhimeraRefused(RefusalCode.ADAPTER_CONTRACT)
        goal, spend, ledger, graph = session.goal, session.spend, session.ledger, session.graph
        return Harvest(
            schema="chimera.harvest/2" if session._retained_sources else "chimera.harvest/1",
            goal=goal,
            documents=session.documents,
            retained_sources=tuple(session._retained_sources.values()),
            ledger=ledger.snapshot(),
            receipt=Receipt(
                fetches=spend.fetches,
                bytes_read=spend.bytes_read,
                judge_calls=spend.judge_calls,
                encoding_calls=spend.encoding_calls,
                encoding_chars=spend.encoding_chars,
                accepted_documents=len(session.documents),
                elapsed_seconds=spend.elapsed,
                stop_reason=stop,
                effective_config=self._config,
                judge=self._judge.model,
            ),
            graph=graph.snapshot() if graph is not None else None,
        )
