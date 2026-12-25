"""Intent → grounded discovery → shared collection → cited, reviewed answer.

Model ports never supply source URLs. Original intent and question identities
remain fixed across rounds; native-text citations are checked before review.
Neither a grade nor the synthesizer's confidence is a completion decision.
"""

import asyncio
import hashlib
import itertools
import re
import time
from collections import Counter
from collections.abc import Awaitable, Callable
from typing import Literal, Protocol, TypeVar, overload
from urllib.parse import unquote, urlsplit

from pydantic import ValidationError

from ghimera.config import GhimeraConfig
from ghimera.continuation import CheckpointStore, ResearchCheckpoint, ResearchSuspended
from ghimera.corpus_evidence import CorpusEvidenceReader
from ghimera.corpus_search_config import CorpusSearchConfig
from ghimera.corpus_types import BoundCorpusDocument
from ghimera.discovery import DiscoveryProviders
from ghimera.discovery_config import DiscoveryProgress
from ghimera.graph_planning import build_context
from ghimera.graph_planning_types import PlanningGraph
from ghimera.loop import CollectionSession, GoalLoop
from ghimera.model_reconciliation import authorization
from ghimera.model_reconciliation_types import (
    ModelAttemptAuthorization,
    ModelReconciliationDecision,
    ModelUnknownObservation,
)
from ghimera.model_retry import retry_transient
from ghimera.model_types import ModelCallEvidence
from ghimera.model_work import (
    FatalModelWorkFailure,
    ModelInvocation,
    port_input,
    record_output,
)
from ghimera.model_work_types import ModelStoredOutput
from ghimera.models import (
    Document,
    Goal,
    LedgerRow,
    LinkCandidate,
    ModelIdentity,
    Scope,
    StopReason,
)
from ghimera.query_work import QueryWork
from ghimera.query_work_types import QueryCursor, QueryReservation
from ghimera.reference_types import ReferenceQuery, ReferenceSource, SearchReference
from ghimera.refusals import (
    GhimeraRefused,
    ModelCancelled,
    ModelFailure,
    RefusalCode,
    refusal_detail,
)
from ghimera.research_config import ResearchConfig
from ghimera.research_recovery_store import ResearchRecoveryStore
from ghimera.research_recovery_types import (
    ResearchControlSnapshot,
    ResearchPendingModel,
    ResearchQueryControlSnapshot,
    ResearchRecoveryModels,
    ResearchRecoveryRead,
)
from ghimera.research_reranking_types import RerankDecision
from ghimera.research_reuse import RetainedResearchSession, RetainedSourceNotice
from ghimera.research_types import (
    AnswerDraft,
    AnswerRequest,
    AnswerReview,
    Assessment,
    Citation,
    EvidenceRequest,
    PlanningRequest,
    QueryTruncation,
    Question,
    ResearchModelResult,
    ResearchPlan,
    ResearchRecord,
    ResearchRequest,
    ResearchResult,
    ResearchRound,
    ReviewRequest,
    SearchObservation,
    SearchQuery,
    SearchRequest,
    SearchResponse,
    answer_order,
    balance_queries,
    language_queries,
    plan_fitted_reason,
    planning_readings,
    round_readings,
    truncate_queries,
)
from ghimera.search import GroundedSearch
from ghimera.search_history import SearchHistory
from ghimera.source_acquisition import SourceAcquisitionRead, SourceAcquisitionSnapshot
from ghimera.source_completion import (
    SourceCompletionRead,
    SourceCompletionRuntime,
    SourceCompletionSnapshot,
)
from ghimera.source_processing import SourceProcessingRead
from ghimera.source_work_types import SourceOperation

T = TypeVar("T", bound=ResearchModelResult)
R = TypeVar("R", bound=ResearchRecord)
ModelEvent = Literal["plan", "assessment", "answer", "review"]


class UnsupportedReview(GhimeraRefused):
    """Preserve the actual rejected review while withholding the proposed answer."""

    def __init__(self, review: AnswerReview) -> None:
        self.review = review
        super().__init__(RefusalCode.UNSUPPORTED_ANSWER)


class IntentPlanner(Protocol):
    @property
    def model(self) -> ModelIdentity: ...

    async def plan(self, request: PlanningRequest) -> ResearchPlan: ...


class ResearchAnalyst(Protocol):
    @property
    def model(self) -> ModelIdentity: ...

    async def assess(self, request: EvidenceRequest) -> Assessment: ...

    async def answer(self, request: AnswerRequest) -> AnswerDraft: ...


class AnswerReviewer(Protocol):
    @property
    def model(self) -> ModelIdentity: ...

    async def review(self, request: ReviewRequest) -> AnswerReview: ...


def scoring_anchor(url: str, title: str, snippet: str) -> str:
    """Text a search lead is scored on: its title, or path words when the title is bare.

    A title that is empty or only names the host ("example.org") says nothing
    about the page; the URL path words (and the snippet, when present) stand in
    so such a lead is not ranked below a well-titled one by accident.
    """
    host = (urlsplit(url).hostname or "").removeprefix("www.")
    bare = title.strip().lower().removeprefix("www.").rstrip("/")
    if bare and bare not in {host, f"https://{host}", f"http://{host}"}:
        return title
    words = " ".join(
        word
        for word in re.split(r"[/_.+\-%=?&]+", unquote(urlsplit(url).path))
        if word and not word.isdigit() and word.lower() not in {"html", "htm", "php", "aspx"}
    )
    return " ".join(part for part in (title.strip(), words, snippet.strip()) if part)


def citation_for(document: Document, start: int, end: int) -> Citation:
    return Citation.from_document(document, start, end)


class CitationValidator:
    def __init__(self, documents: tuple[Document, ...]) -> None:
        self._documents = documents

    def validate(self, citations: tuple[Citation, ...]) -> None:
        for citation in citations:
            if not any(citation.matches(doc) for doc in self._documents):
                raise GhimeraRefused(RefusalCode.UNSUPPORTED_ANSWER)


class ResearchScopeCompiler:
    """Owner policy authorizes discovery; search hits authorize individual URLs."""

    def __init__(self, policy: ResearchConfig) -> None:
        self._policy = policy
        self._hosts = set(policy.allowed_hosts)

    def accept(self, url: str) -> bool:
        try:
            host = urlsplit(url).hostname
            if host is None or host in self._policy.denied_hosts:
                return False
            if self._policy.source_policy == "configured_only" and host not in self._hosts:
                return False
            if host not in self._hosts and len(self._hosts) >= self._policy.max_source_hosts:
                return False
            candidate = Scope(
                allowed_hosts=(host,),
                max_depth=self._policy.max_depth,
                content_types=self._policy.content_types,
                allowed_ports=self._policy.allowed_ports,
            )
            if not candidate.permits(url):
                return False
            self._hosts.add(host)
            return True
        except (ValueError, ValidationError):
            return False

    def include_reference_hosts(self, hosts: tuple[str, ...]) -> None:
        """Reserve previously admitted reference hosts before new discovery.

        Reference admission already enforces this policy against the current
        discovery scope. This handoff prevents follow-up rounds spending the
        same remaining host capacity a second time.
        """
        combined = self._hosts | set(hosts)
        if len(combined) > self._policy.max_source_hosts:
            raise GhimeraRefused(RefusalCode.RESEARCH_CONTRACT)
        self._hosts = combined

    def scope(self) -> Scope | None:
        if not self._hosts:
            return None
        return Scope(
            allowed_hosts=tuple(sorted(self._hosts)),
            max_depth=self._policy.max_depth,
            content_types=self._policy.content_types,
            allowed_ports=self._policy.allowed_ports,
        )

    @property
    def hosts(self) -> tuple[str, ...]:
        return tuple(sorted(self._hosts))

    def restore_hosts(
        self,
        checkpoint: ResearchCheckpoint
        | ResearchControlSnapshot
        | ResearchQueryControlSnapshot
        | SourceCompletionSnapshot
        | SourceAcquisitionSnapshot,
    ) -> None:
        observed = {
            urlsplit(row.url).hostname
            for row in checkpoint.progress.harvest.ledger
            if row.event == "discovery" and row.url is not None
        } | {urlsplit(seed).hostname for seed in checkpoint.request.seeds}
        allowed = (
            set(self._policy.allowed_hosts) | observed | set(checkpoint.session.reference_hosts)
        )
        hosts = set(checkpoint.admitted_hosts)
        if (
            len(hosts) != len(checkpoint.admitted_hosts)
            or len(hosts) > self._policy.max_source_hosts
            or not hosts <= allowed
            or hosts & set(self._policy.denied_hosts)
            or (
                self._policy.source_policy == "configured_only"
                and not hosts <= set(self._policy.allowed_hosts)
            )
        ):
            raise ValueError("restored discovery scope requires original admitted hosts")
        self._hosts = hosts


class ModelCalls:
    """One accounting owner for all research model phases, including failures."""

    def __init__(
        self,
        session: CollectionSession,
        policy: ResearchConfig,
        *,
        before_call: Callable[[ModelEvent, ModelIdentity, ResearchRecord], None] | None = None,
        recovery: ResearchRecoveryRead | None = None,
    ) -> None:
        self._session, self._policy = session, policy
        self._before_call, self._recovery = before_call, recovery

    @overload
    def replay(
        self,
        event: Literal["plan"],
        model: ModelIdentity,
        request: ResearchRecord,
        *,
        intent_sequence: int,
    ) -> ResearchPlan: ...

    @overload
    def replay(
        self,
        event: Literal["assessment"],
        model: ModelIdentity,
        request: ResearchRecord,
        *,
        intent_sequence: int,
    ) -> Assessment: ...

    @overload
    def replay(
        self,
        event: Literal["answer"],
        model: ModelIdentity,
        request: ResearchRecord,
        *,
        intent_sequence: int,
    ) -> AnswerDraft: ...

    @overload
    def replay(
        self,
        event: Literal["review"],
        model: ModelIdentity,
        request: ResearchRecord,
        *,
        intent_sequence: int,
    ) -> AnswerReview: ...

    def replay(
        self,
        event: ModelEvent,
        model: ModelIdentity,
        request: ResearchRecord,
        *,
        intent_sequence: int,
    ) -> ResearchPlan | Assessment | AnswerDraft | AnswerReview:
        """Read an original return through its owning schema, without a service collaborator.

        Callers retain their normal citation, ontology and independent-review
        checks. A replay record acknowledges a local read, not downstream apply.
        Explicit intent sequence distinguishes identical but separate requests.
        """
        if len(request.model_dump_json(exclude={"documents"})) > self._policy.max_model_input_chars:
            raise GhimeraRefused(RefusalCode.RESEARCH_CONTRACT)
        invocation = ModelInvocation(
            self._session.spend,
            self._session.ledger,
            phase=event,
            model=model,
            request=port_input(self._session.spend, request),
            replay_intent_sequence=intent_sequence,
        )

        def decode(
            stored: ModelStoredOutput,
        ) -> ResearchPlan | Assessment | AnswerDraft | AnswerReview:
            body = stored.body()
            if event == "plan":
                result: ResearchPlan | Assessment | AnswerDraft | AnswerReview = (
                    ResearchPlan.model_validate_json(body)
                )
            elif event == "assessment":
                result = Assessment.model_validate_json(body)
            elif event == "answer":
                result = AnswerDraft.model_validate_json(body)
            else:
                result = AnswerReview.model_validate_json(body)
            if result.model_call is not None and (
                result.model_call.service.model_id != model.model_id
                or result.model_call.service.revision != model.revision
            ):
                raise FatalModelWorkFailure("retained research answer changed its original model")
            return result

        return invocation.replay(decode)

    async def invoke(
        self,
        event: ModelEvent,
        model: ModelIdentity,
        request: R,
        call: Callable[[R], Awaitable[T]],
        *,
        result_type: type[T] | None = None,
    ) -> T:
        # Documents are retained objects, not the model's serialized context.
        # Concrete model ports apply the same limit to their bounded prompt.
        if len(request.model_dump_json(exclude={"documents"})) > self._policy.max_model_input_chars:
            raise GhimeraRefused(RefusalCode.RESEARCH_CONTRACT)
        spend, ledger = self._session.spend, self._session.ledger
        if model.location == "external":
            raise GhimeraRefused(RefusalCode.MODEL_UNAVAILABLE)
        recovery = self._recovery
        attempt = None
        if recovery is not None:
            saved = recovery.snapshot
            if not isinstance(saved, ResearchControlSnapshot):
                raise FatalModelWorkFailure("query recovery cannot replace a model-phase boundary")
            if (
                saved.phase != event
                or saved.pending_model.model != model
                or port_input(spend, request) != port_input(spend, saved.model_request)
            ):
                raise FatalModelWorkFailure("recovery must continue its exact original model phase")
            self._recovery = None
            if recovery.intent_sequence is not None:
                if result_type is None:
                    raise FatalModelWorkFailure("recovery requires its owning result schema")
                replaying = ModelInvocation(
                    spend,
                    ledger,
                    phase=event,
                    model=model,
                    request=port_input(spend, request),
                    replay_intent_sequence=recovery.intent_sequence,
                )

                def decode(stored: ModelStoredOutput) -> T:
                    return result_type.model_validate_json(stored.body())

                retained_result = replaying.replay(decode)
                # A crash may have happened before the ordinary phase event was
                # appended. Reuse that event if present; never invent another
                # remote invocation or quota reservation.
                if recovery.journal.rows[-1].model_ack is not None:
                    ledger.append(
                        LedgerRow(
                            sequence=ledger.next_sequence,
                            event=event,
                            model=model,
                            model_call=retained_result.model_call,
                            reason="model_response:" + retained_result.content_digest(),
                            planning_graph=request.graph_context
                            if isinstance(request, PlanningRequest)
                            else None,
                        )
                    )
                return retained_result
            attempt = recovery.attempt
        if self._before_call is not None and attempt is None:
            self._before_call(event, model, request)

        async def once() -> T:
            invocation = ModelInvocation(
                spend,
                ledger,
                phase=event,
                model=model,
                request=port_input(spend, request),
                attempt=attempt,
            )
            started, code, result = spend.clock(), None, None
            detail: str | None = None
            model_call: ModelCallEvidence | None = None
            try:
                result = await invocation.invoke(lambda: call(request), record_output)
                model_call = result.model_call
                return result
            except TimeoutError:
                code = RefusalCode.BOUND_EXCEEDED
                detail = "research model call passed its service deadline without answering"
                raise GhimeraRefused(code, detail) from None
            except GhimeraRefused as exc:
                code, detail = exc.code, exc.detail
                if isinstance(exc, ModelFailure):
                    model_call = exc.model_call
                raise
            except ValidationError:
                code = RefusalCode.MODEL_UNAVAILABLE
                raise GhimeraRefused(code) from None
            except asyncio.CancelledError as exc:
                code = RefusalCode.MODEL_UNAVAILABLE
                if isinstance(exc, ModelCancelled):
                    model_call = exc.model_call
                raise
            finally:
                ledger.append(
                    LedgerRow(
                        sequence=ledger.next_sequence,
                        event=event,
                        model=model,
                        model_call=model_call,
                        refusal=code,
                        detail=detail,
                        reason="model_failed"
                        if code
                        else "model_response:" + result.content_digest()
                        if result is not None
                        else "model_cancelled",
                        latency_seconds=max(0.0, spend.clock() - started),
                        planning_graph=request.graph_context
                        if isinstance(request, PlanningRequest)
                        else None,
                    )
                )

        if attempt is None and spend.config.model_work is None:
            # A transient planner/analyst refusal is retried; each try is accounted.
            return await retry_transient(spend.config.model_retry, once)
        return await once()


class ResearchLoop:
    def __init__(
        self,
        *,
        config: GhimeraConfig,
        collector: GoalLoop,
        search: GroundedSearch | DiscoveryProviders,
        planner: IntentPlanner,
        analyst: ResearchAnalyst,
        reviewer: AnswerReviewer,
        retained_reader: CorpusEvidenceReader | None = None,
    ) -> None:
        policy = config.research
        if policy is None or collector.config != config:
            raise GhimeraRefused(RefusalCode.RESEARCH_CONTRACT)
        if (policy.retained_evidence is not None) != (retained_reader is not None) or (
            policy.retained_evidence is not None
            and retained_reader is not None
            and retained_reader.policy != policy.retained_evidence.reader
        ):
            raise ValueError("retained research requires its exact configured corpus reader")
        if isinstance(search, DiscoveryProviders):
            if config.discovery != search.policy:
                raise ValueError("discovery ports require the exact effective strategy recipe")
        elif config.discovery is not None:
            raise ValueError("a discovery recipe requires its bound provider set")
        if (
            isinstance(config.search, CorpusSearchConfig)
            and search.identity != config.search.identity
        ):
            raise ValueError("corpus discovery requires its exact configured search identity")
        if any(
            model.location == "external"
            for model in (planner.model, analyst.model, reviewer.model, collector.judge_model)
        ):
            raise GhimeraRefused(RefusalCode.MODEL_UNAVAILABLE)
        if policy.require_distinct_reviewer and (
            reviewer.model.model_id,
            reviewer.model.revision,
        ) == (analyst.model.model_id, analyst.model.revision):
            raise GhimeraRefused(RefusalCode.RESEARCH_CONTRACT)
        self._config, self._policy = config, policy
        self._collector, self._search = collector, search
        self._planner, self._analyst, self._reviewer = planner, analyst, reviewer
        self._retained_reader = retained_reader
        recovery_policy = config.research_recovery
        if recovery_policy is not None and recovery_policy.query_control is not None:
            if policy.search_concurrency != 1 or (
                config.discovery is not None
                and (
                    config.discovery.provider_concurrency != 1
                    or config.discovery.mode == "fanout"
                    or config.discovery.cold_start_fanout
                )
            ):
                raise ValueError(
                    "selected serial query recovery cannot adopt overlapping query execution"
                )
        if config.graph is not None and config.graph.enabled:
            roles = {role.name for role in config.graph.roles}
            if not {"question", "query"} <= roles:
                raise GhimeraRefused(RefusalCode.GRAPH_CONTRACT)
            by_name = {relation.name: relation for relation in config.graph.relations}
            for name, source, target in (
                ("question_for", "question", "intent"),
                ("query_for", "query", "question"),
                ("discovered", "source", "query"),
            ):
                relation = by_name.get(name)
                if (
                    relation is None
                    or relation.semantic
                    or source not in relation.source_roles
                    or target not in relation.target_roles
                ):
                    raise GhimeraRefused(RefusalCode.GRAPH_CONTRACT)

    async def _trace_plan(self, session: CollectionSession, plan: ResearchPlan) -> dict[str, str]:
        graph = session.graph
        result: dict[str, str] = {}
        if graph is None:
            return result
        questions = {
            question.id: graph.node(
                "question",
                f"{graph.intent_id}:{question.id}:{question.text}",
                question.text,
                self._planner.model.revision,
            )
            for question in plan.questions
        }
        await graph.append(
            nodes=tuple(questions.values()),
            edges=tuple(
                graph.edge("question_for", node.id, graph.intent_id, self._planner.model.revision)
                for node in questions.values()
            ),
        )
        for query in plan.queries:
            node = graph.node(
                "query",
                graph.intent_id + ":" + query.content_digest(),
                query.text,
                self._planner.model.revision,
            )
            await graph.append(
                nodes=(node,),
                edges=tuple(
                    graph.edge(
                        "query_for", node.id, questions[qid].id, self._planner.model.revision
                    )
                    for qid in query.question_ids
                ),
            )
            result[query.content_digest()] = node.id
        return result

    def _fit_plan(
        self, session: CollectionSession, plan: ResearchPlan, languages: tuple[str, ...]
    ) -> tuple[ResearchPlan, tuple[SearchQuery, ...], tuple[QueryTruncation, ...]]:
        """A compliant plan is never refused for its size: overlong query texts are cut
        at a word boundary and queries over the per-round bound are omitted, balanced
        across languages and questions. Both are journaled and kept on the round."""
        queries, truncations = truncate_queries(plan.queries, self._policy.max_query_chars)
        queries, omitted = balance_queries(queries, self._policy.max_queries_per_round, languages)
        for item in truncations:
            session.ledger.append(
                LedgerRow(
                    sequence=session.ledger.next_sequence,
                    event="policy",
                    reason=refusal_detail(
                        f"query_truncated to {len(item.text)} chars "
                        f"({item.language or 'any'}): {item.text}"
                    ),
                )
            )
        self._journal_omitted(session, omitted)
        if not truncations and not omitted:
            return plan, (), ()
        fitted = plan.model_copy(update={"queries": queries})
        # The plan row keeps the raw response digest as evidence; this row binds it to
        # the fitted plan the round actually runs.
        session.ledger.append(
            LedgerRow(
                sequence=session.ledger.next_sequence,
                event="policy",
                reason=plan_fitted_reason(
                    plan.content_digest(),
                    fitted.content_digest(),
                    len(omitted),
                    len(truncations),
                ),
            )
        )
        return fitted, omitted, truncations

    def _journal_omitted(
        self, session: CollectionSession, omitted: tuple[SearchQuery, ...]
    ) -> None:
        for query in omitted:
            session.ledger.append(
                LedgerRow(
                    sequence=session.ledger.next_sequence,
                    event="policy",
                    reason=refusal_detail(
                        f"query_omitted over max_queries_per_round "
                        f"{self._policy.max_queries_per_round} "
                        f"({query.language or 'any'}): {query.text}"
                    ),
                )
            )

    def _validate_plan(
        self,
        plan: ResearchPlan,
        questions: tuple[Question, ...],
        context: PlanningGraph | None = None,
    ) -> None:
        ids = {question.id for question in plan.questions}
        if (
            len(ids) != len(plan.questions)
            or len(ids) > self._policy.max_questions
            or any(not question.text.strip() for question in plan.questions)
            or (questions and plan.questions != questions)
            or len(plan.queries) > self._policy.max_queries_per_round
            or any(
                len(query.text) > self._policy.max_query_chars
                or not query.text.strip()
                or not set(query.question_ids) <= ids
                or len(set(query.question_ids)) != len(query.question_ids)
                or not set(query.graph_refs)
                <= (context.references if context is not None else frozenset())
                for query in plan.queries
            )
        ):
            raise GhimeraRefused(RefusalCode.RESEARCH_CONTRACT)

    def _validate_assessment(
        self,
        assessment: Assessment,
        questions: tuple[Question, ...],
        documents: tuple[Document, ...],
    ) -> None:
        ids = {question.id for question in questions}
        if {item.question_id for item in assessment.coverage} != ids or len(
            assessment.coverage
        ) != len(ids):
            raise GhimeraRefused(RefusalCode.RESEARCH_CONTRACT)
        validator = CitationValidator(documents)
        for item in assessment.coverage:
            validator.validate(item.citations)

    def _validate_answer(
        self,
        answer: AnswerDraft,
        questions: tuple[Question, ...],
        documents: tuple[Document, ...],
    ) -> None:
        ids = {question.id for question in questions}
        referenced = {qid for claim in answer.claims for qid in claim.question_ids}
        if (
            referenced != ids
            or sum(len(claim.text) for claim in answer.claims) > self._policy.max_answer_chars
        ):
            raise GhimeraRefused(RefusalCode.UNSUPPORTED_ANSWER)
        validator = CitationValidator(documents)
        for claim in answer.claims:
            validator.validate(claim.citations)

    def _refuse(
        self,
        session: CollectionSession,
        code: RefusalCode,
        *,
        url: str | None = None,
        detail: str | None = None,
    ) -> None:
        session.ledger.append(
            LedgerRow(
                sequence=session.ledger.next_sequence,
                event="refusal",
                refusal=code,
                url=url,
                reason=code.value,
                detail=detail,
            )
        )

    async def _discover(
        self,
        session: CollectionSession,
        queries: tuple[SearchQuery, ...],
        compiler: ResearchScopeCompiler,
        trace: dict[str, str],
        history: SearchHistory,
        *,
        query_factory: Callable[[QueryCursor], QueryWork] | None = None,
        restored_cursor: QueryCursor | None = None,
        round_number: int = 1,
    ) -> tuple[str, ...]:
        semaphore = asyncio.Semaphore(self._policy.search_concurrency)

        async def search(query: SearchQuery) -> tuple[str, ...]:
            async with semaphore:
                try:
                    observations = await history.discover_many(query)
                    return tuple(
                        hit.url for observation in observations for hit in observation.response.hits
                    )
                except GhimeraRefused as exc:
                    self._refuse(session, exc.code, detail=exc.detail)
                    return ()

        if query_factory is None:
            completed = await asyncio.gather(
                *(search(query) for query in queries), return_exceptions=True
            )
        else:
            completed = []
            for index, query in enumerate(queries):
                cursor = QueryCursor(
                    stage="discovery", round_number=round_number, query_index=index
                )
                if restored_cursor is not None and index < restored_cursor.query_index:
                    observations = history.completed(cursor)
                else:

                    def factory(
                        provider_index: int,
                        provider: GroundedSearch,
                        current_cursor: QueryCursor = cursor,
                    ) -> QueryWork:
                        return query_factory(
                            current_cursor.model_copy(update={"provider_index": provider_index})
                        )

                    try:
                        observations = await history.discover_many(
                            query,
                            query_factory=factory,
                            restored_cursor=restored_cursor
                            if restored_cursor is not None and index == restored_cursor.query_index
                            else None,
                        )
                    except GhimeraRefused as exc:
                        self._refuse(session, exc.code, detail=exc.detail)
                        observations = ()
                completed.append(
                    tuple(hit.url for obs in observations for hit in obs.response.hits)
                )
        batches: list[tuple[str, ...]] = []
        for outcome in completed:
            if isinstance(outcome, BaseException):
                raise outcome
            batches.append(outcome)
        accepted: dict[str, None] = {}
        for query, batch in zip(queries, batches, strict=True):
            for url in batch:
                if compiler.accept(url):
                    accepted[url] = None
                    session.ledger.append(
                        LedgerRow(
                            sequence=session.ledger.next_sequence,
                            event="discovery",
                            url=url,
                            reason=f"grounded:{self._search.identity[0]}@{self._search.identity[1]}",
                        )
                    )
                    if session.graph is not None:
                        await session.graph.discovered(url, trace[query.content_digest()])
                else:
                    self._refuse(
                        session,
                        RefusalCode.OUT_OF_SCOPE,
                        url=url,
                        detail="research source policy did not admit this discovered URL",
                    )
        return tuple(accepted)

    def _validate_suspend(self, suspend_after_rounds: int | None) -> None:
        if suspend_after_rounds is not None and (
            type(suspend_after_rounds) is not int
            or suspend_after_rounds <= 0
            or self._config.continuation is None
        ):
            raise ValueError("round suspension requires a positive count and continuation policy")

    async def run(
        self,
        request: ResearchRequest,
        *,
        run_id: str | None = None,
        suspend_after_rounds: int | None = None,
    ) -> ResearchResult:
        self._validate_suspend(suspend_after_rounds)
        if (
            self._config.continuation is not None or self._config.research_recovery is not None
        ) and run_id is None:
            raise ValueError("durable continuation requires an explicit run identity")
        request = ResearchRequest.model_validate(request.model_dump())
        session = await self._collector.open(
            Goal(text=request.intent, seeds=request.seeds), run_id=run_id
        )
        try:
            return await self._drive(
                request, session, run_id=run_id, suspend_after_rounds=suspend_after_rounds
            )
        finally:
            session.close()

    async def resume(
        self,
        run_id: str,
        *,
        checkpoint_sha256: str,
        suspend_after_rounds: int | None = None,
    ) -> ResearchResult:
        self._validate_suspend(suspend_after_rounds)
        checkpoint = CheckpointStore(self._config, run_id).read(checkpoint_sha256)
        progress = checkpoint.progress
        if (
            progress.planner,
            progress.analyst,
            progress.reviewer,
            progress.search_provider,
            progress.search_revision,
        ) != (
            self._planner.model,
            self._analyst.model,
            self._reviewer.model,
            self._search.identity[0],
            self._search.identity[1],
        ):
            raise ValueError("continuation requires the original bound model and search identities")
        downtime = time.time() - checkpoint.saved_at
        if downtime < 0:
            raise ValueError("wall clock moved backwards since the checkpoint")
        compiler = ResearchScopeCompiler(self._policy)
        compiler.restore_hosts(checkpoint)
        session = await self._collector.restore(
            run_id,
            progress.harvest,
            checkpoint.session,
            search_calls=progress.search_calls,
            downtime_seconds=downtime,
        )
        try:
            return await self._drive(
                checkpoint.request,
                session,
                run_id=run_id,
                checkpoint=checkpoint,
                suspend_after_rounds=suspend_after_rounds,
            )
        finally:
            session.close()

    def recovery_models(self) -> ResearchRecoveryModels:
        """Return the currently bound collaborators without invoking any of them."""
        return ResearchRecoveryModels(
            planner=self._planner.model,
            analyst=self._analyst.model,
            reviewer=self._reviewer.model,
            search_provider=self._search.identity[0],
            search_revision=self._search.identity[1],
        )

    def source_runtime(self) -> SourceCompletionRuntime:
        return self._collector.source_runtime()

    def observe_model_unknown(
        self, run_id: str, *, snapshot_sha256: str
    ) -> ModelUnknownObservation:
        policy = self._config.research_recovery
        if policy is None:
            raise ValueError("unknown observation requires explicit original recovery policy")
        saved = ResearchRecoveryStore(self._config, run_id, policy).read(
            snapshot_sha256, expected_models=self.recovery_models(), observe_unknown=True
        )
        if saved.observation is None:
            raise ValueError("no admissible original unknown model invocation")
        return saved.observation

    def model_attempt_history(self, run_id: str) -> tuple[ModelAttemptAuthorization, ...]:
        policy = self._config.research_recovery
        if policy is None or policy.model_reconciliation is None:
            raise ValueError("attempt history requires original explicit decision policy")
        return ResearchRecoveryStore(self._config, run_id, policy).attempt_history()

    async def reconcile_model(
        self, decision: ModelReconciliationDecision
    ) -> ModelAttemptAuthorization:
        """Reserve a caller-chosen new attempt, without contacting any model/source."""
        decision = ModelReconciliationDecision.model_validate(decision.model_dump())
        policy = self._config.research_recovery
        if policy is None:
            raise ValueError("model decision requires explicit original recovery policy")
        recovery = ResearchRecoveryStore(self._config, decision.observed.run_id, policy).read(
            decision.observed.snapshot_sha256,
            expected_models=self.recovery_models(),
            decision=decision,
        )
        saved = recovery.snapshot
        if not isinstance(saved, ResearchControlSnapshot):
            raise ValueError("caller model decision requires its original model control")
        downtime = time.time() - saved.saved_at
        if downtime < 0:
            raise ValueError("wall clock moved backwards since original snapshot")
        ResearchScopeCompiler(self._policy).restore_hosts(saved)
        session = await self._collector.restore(
            saved.run_id,
            saved.progress.harvest,
            saved.session,
            search_calls=saved.progress.search_calls,
            downtime_seconds=downtime,
            model_return=recovery,
        )
        try:
            ModelInvocation(
                session.spend,
                session.ledger,
                phase=saved.phase,
                model=saved.pending_model.model,
                request=port_input(session.spend, saved.model_request),
                decision=decision,
            )
            return authorization(session.ledger.snapshot()[-1])
        finally:
            session.close()

    async def recover(
        self,
        run_id: str,
        *,
        snapshot_sha256: str,
        boundary: Literal[
            "model_return",
            "source_completion",
            "query_return",
            "source_acquisition",
            "source_processing",
        ] = "model_return",
        attempt: ModelAttemptAuthorization | None = None,
    ) -> ResearchResult:
        """Adopt one acknowledged model return at its saved native phase.

        Unknown calls and later source/graph effects require reconciliation;
        this is deliberately separate from legacy round-boundary resume.
        """
        policy = self._config.research_recovery
        if policy is None:
            raise ValueError("model-boundary recovery requires explicit configured policy")
        if boundary == "source_processing":
            if attempt is not None:
                raise ValueError("model attempt cannot authorize source processing")
            from ghimera.source_work import SourceWorkStore

            processing = SourceWorkStore.processing_read(
                self._config,
                run_id,
                snapshot_sha256,
                expected_models=self.recovery_models(),
                expected_runtime=self.source_runtime(),
            )
            original = processing.cursor.original
            downtime = time.time() - original.saved_at
            if downtime < 0:
                raise ValueError("wall clock moved backwards since original source cut")
            ResearchScopeCompiler(self._policy).restore_hosts(original)
            session = await self._collector.restore(
                run_id,
                original.progress.harvest,
                original.session,
                search_calls=original.progress.search_calls,
                downtime_seconds=downtime,
                processing=processing,
            )
            # The pending reading's logical request names the round's sub-questions.
            session.reading_questions = original.progress.questions
            try:
                stopped = await self._collector.process_processing(session, processing)
                if stopped == "failed":
                    raise ValueError("source processing did not complete its original consumer")
                return await self._drive(
                    original.request, session, run_id=run_id, source_processing=processing
                )
            finally:
                session.close()
        if boundary == "source_acquisition":
            if attempt is not None:
                raise ValueError("model attempt cannot authorize acquired-source adoption")
            from ghimera.source_work import SourceWorkStore

            acquisition = SourceWorkStore.acquisition(
                self._config,
                run_id,
                snapshot_sha256,
                expected_models=self.recovery_models(),
                expected_runtime=self.source_runtime(),
            )
            saved_acquired = acquisition.snapshot
            downtime = time.time() - saved_acquired.saved_at
            if downtime < 0:
                raise ValueError("wall clock moved backwards since original acquisition")
            ResearchScopeCompiler(self._policy).restore_hosts(saved_acquired)
            session = await self._collector.restore(
                run_id,
                saved_acquired.progress.harvest,
                saved_acquired.session,
                search_calls=saved_acquired.progress.search_calls,
                downtime_seconds=downtime,
                acquisition=acquisition,
            )
            try:
                return await self._drive(
                    saved_acquired.request, session, run_id=run_id, source_acquisition=acquisition
                )
            finally:
                session.close()
        if boundary == "source_completion":
            if attempt is not None:
                raise ValueError("model attempt cannot recover a source completion boundary")
            from ghimera.source_work import SourceWorkStore

            source = SourceWorkStore.completion(
                self._config,
                run_id,
                snapshot_sha256,
                expected_models=self.recovery_models(),
                expected_runtime=self.source_runtime(),
            )
            saved_source = source.snapshot
            downtime = time.time() - saved_source.saved_at
            if downtime < 0:
                raise ValueError("wall clock moved backwards since source completion")
            ResearchScopeCompiler(self._policy).restore_hosts(saved_source)
            session = await self._collector.restore(
                run_id,
                saved_source.progress.harvest,
                saved_source.session,
                search_calls=saved_source.progress.search_calls,
                downtime_seconds=downtime,
            )
            try:
                return await self._drive(
                    saved_source.request, session, run_id=run_id, source_recovery=source
                )
            finally:
                session.close()
        recovery = ResearchRecoveryStore(self._config, run_id, policy).read(
            snapshot_sha256,
            expected_models=self.recovery_models(),
            attempt=attempt,
        )
        saved = recovery.snapshot
        if isinstance(saved, ResearchQueryControlSnapshot):
            if boundary != "query_return":
                raise ValueError("query control requires its explicitly selected recovery boundary")
            self.validate_query_recovery(recovery)
        elif boundary == "query_return":
            raise ValueError("query recovery requires its original query control snapshot")
        downtime = time.time() - saved.saved_at
        if downtime < 0:
            raise ValueError("wall clock moved backwards since the control snapshot")
        ResearchScopeCompiler(self._policy).restore_hosts(saved)
        session = await self._collector.restore(
            run_id,
            saved.progress.harvest,
            saved.session,
            search_calls=saved.progress.search_calls,
            downtime_seconds=downtime,
            model_return=recovery,
        )
        try:
            return await self._drive(saved.request, session, run_id=run_id, recovery=recovery)
        finally:
            session.close()

    def validate_query_recovery(self, recovery: ResearchRecoveryRead) -> None:
        saved = recovery.snapshot
        if not isinstance(
            saved, ResearchQueryControlSnapshot
        ) or saved.runtime_json != record_output(self.source_runtime()):
            raise ValueError("query recovery changed its original native runtime")
        reservation = saved.pending_query
        ack = (
            recovery.journal.rows[recovery.query_ack_sequence].query_ack
            if recovery.query_ack_sequence is not None
            else None
        )
        if reservation.channel == "retained":
            from ghimera.corpus_evidence import CorpusEvidenceBundle

            if self._retained_reader is None:
                raise ValueError("query recovery lost its original retained reader")
            text = reservation.request_json.decode()
            if self._retained_reader.query_binding(text) != reservation.corpus:
                raise ValueError("retained query corpus generation/recipe/model changed")
            if recovery.query_sequence is not None:
                bundle = (
                    CorpusEvidenceBundle.model_validate_json(ack.result_json)
                    if ack is not None and ack.result_json is not None
                    else None
                )
                self._retained_reader.admit_query(reservation, bundle=bundle)
        else:
            providers = (
                self._search.providers
                if isinstance(self._search, DiscoveryProviders)
                else (self._search,)
            )
            provider = next(
                (
                    p
                    for p in providers
                    if p.identity == (reservation.provider, reservation.provider_revision)
                ),
                None,
            )
            if provider is None:
                raise ValueError("query recovery changed its original discovery provider")
            request = SearchRequest.model_validate_json(reservation.request_json)
            if provider.query_binding(request.query) != reservation.corpus:
                raise ValueError("discovery corpus generation/recipe/model changed")
            if recovery.query_sequence is not None:
                response = (
                    SearchResponse.model_validate_json(ack.result_json)
                    if ack is not None and ack.result_json is not None
                    else None
                )
                provider.admit_query(reservation, response)

    @classmethod
    def _answer_sources(
        cls, session: CollectionSession, reuse: RetainedResearchSession | None
    ) -> tuple[tuple[Document, ...], tuple[RetainedSourceNotice, ...]]:
        """Pages the assessment and answer USE: direct first, then supporting, then
        the rest; a page graded unrelated stays in the corpus and graph but not here."""
        documents = answer_order(cls._documents(session, reuse))
        kept = {BoundCorpusDocument(doc).identity for doc in documents}
        notices = tuple(notice for notice in cls._notices(reuse) if notice.document_sha256 in kept)
        return documents, notices

    @staticmethod
    def _documents(
        session: CollectionSession, reuse: RetainedResearchSession | None
    ) -> tuple[Document, ...]:
        if reuse is None:
            return session.evidence_documents
        originals = {
            BoundCorpusDocument(doc).identity: doc
            for doc in session.evidence_documents + reuse.report.documents
        }
        return tuple(originals.values())

    @staticmethod
    def _notices(reuse: RetainedResearchSession | None) -> tuple[RetainedSourceNotice, ...]:
        return reuse.report.notices if reuse is not None else ()

    async def _retrieve(
        self,
        session: CollectionSession,
        reuse: RetainedResearchSession | None,
        text: str,
        *,
        query_work: QueryWork | None = None,
    ) -> None:
        if reuse is None:
            return
        # A refused cache search never stops source discovery.
        try:
            decision: RerankDecision | None = None
            if self._policy.reranking is not None:
                operation_key = (
                    "retained:" + str(session.ledger.next_sequence)
                    if query_work is not None
                    else "retained:" + hashlib.sha256(text.encode()).hexdigest()
                )
                if query_work is not None and query_work.original is not None:
                    original_key = query_work.original.rerank_operation_key
                    if original_key is None:
                        raise ValueError("learned query lost its original score operation key")
                    operation_key = original_key
                decision = RerankDecision(
                    schema="ghimera.rerank-decision/1",
                    action="fresh",
                    operation_key=operation_key,
                )
            await reuse.query(
                text,
                rerank_decision=decision,
                query_work=query_work,
            )
        except GhimeraRefused as exc:
            self._refuse(session, exc.code, detail=exc.detail)
        if session.graph is not None:
            for original in reuse.report.graph_originals:
                await self._collector.admit_retained(session, original)

    async def _assess(
        self,
        session: CollectionSession,
        reuse: RetainedResearchSession | None,
        request: ResearchRequest,
        questions: tuple[Question, ...],
        *,
        calls: ModelCalls | None = None,
    ) -> Assessment:
        documents, notices = self._answer_sources(session, reuse)
        evidence = EvidenceRequest(
            intent=request.intent,
            questions=questions,
            documents=documents,
            retained_sources=notices,
        )
        result = await (calls or ModelCalls(session, self._policy)).invoke(
            "assessment",
            self._analyst.model,
            evidence,
            self._analyst.assess,
            result_type=Assessment,
        )
        self._validate_assessment(result, questions, documents)
        return result

    async def _answer(
        self,
        session: CollectionSession,
        request: ResearchRequest,
        questions: tuple[Question, ...],
        assessment: Assessment,
        reuse: RetainedResearchSession | None = None,
        *,
        calls: ModelCalls | None = None,
        recovered_candidate: AnswerDraft | None = None,
    ) -> tuple[AnswerDraft, AnswerReview]:
        calls = calls or ModelCalls(session, self._policy)
        documents, notices = self._answer_sources(session, reuse)
        answering = AnswerRequest(
            intent=request.intent,
            questions=questions,
            documents=documents,
            retained_sources=notices,
            assessment=assessment,
        )
        candidate = recovered_candidate or await calls.invoke(
            "answer",
            self._analyst.model,
            answering,
            self._analyst.answer,
            result_type=AnswerDraft,
        )
        self._validate_answer(candidate, questions, documents)
        reviewing = ReviewRequest(
            intent=request.intent,
            questions=questions,
            documents=documents,
            retained_sources=notices,
            answer=candidate,
        )
        checked = await calls.invoke(
            "review",
            self._reviewer.model,
            reviewing,
            self._reviewer.review,
            result_type=AnswerReview,
        )
        if (
            checked.answer_digest != candidate.content_digest()
            or not checked.intent_covered
            or len(checked.claims) != len(candidate.claims)
            or {item.index for item in checked.claims} != set(range(len(candidate.claims)))
            or any(item.verdict != "supported" for item in checked.claims)
            or candidate.confidence < self._policy.min_answer_confidence
        ):
            raise UnsupportedReview(checked)
        return candidate, checked

    def _save(
        self,
        request: ResearchRequest,
        session: CollectionSession,
        run_id: str | None,
        compiler: ResearchScopeCompiler,
        history: SearchHistory,
        questions: tuple[Question, ...],
        rounds: list[ResearchRound],
        assessment: Assessment | None,
        *,
        suspend: bool,
        reuse: RetainedResearchSession | None = None,
    ) -> None:
        if self._config.continuation is None:
            return
        if run_id is None:
            raise ValueError("checkpoint requires its original run identity")
        saved_at = time.time()
        progress = ResearchResult(
            schema="chimera.research-result/3"
            if reuse is not None
            else "chimera.research-result/2",
            status="partial",
            stop_reason="rounds_exhausted",
            harvest=self._collector.snapshot(session),
            questions=questions,
            rounds=tuple(rounds),
            unresolved=tuple(question.id for question in questions),
            answer=None,
            review=None,
            planner=self._planner.model,
            analyst=self._analyst.model,
            reviewer=self._reviewer.model,
            search_provider=self._search.identity[0],
            search_revision=self._search.identity[1],
            search_calls=session.spend.search_calls,
            search_observations=history.observations,
            retrieval=reuse.report if reuse is not None else None,
        )
        saved = ResearchCheckpoint(
            schema="ghimera.research-checkpoint/1",
            run_id=run_id,
            saved_at=saved_at,
            request=request,
            progress=progress,
            session=session.checkpoint_state(),
            admitted_hosts=compiler.hosts,
            assessment=assessment,
            next_action="answer"
            if assessment is not None
            and all(item.status == "answered" for item in assessment.coverage)
            else "plan",
        )
        receipt = CheckpointStore(self._config, run_id).write(saved)
        if suspend:
            raise ResearchSuspended(receipt)

    async def _drive(
        self,
        request: ResearchRequest,
        session: CollectionSession,
        *,
        run_id: str | None,
        checkpoint: ResearchCheckpoint | None = None,
        recovery: ResearchRecoveryRead | None = None,
        source_recovery: SourceCompletionRead | None = None,
        source_acquisition: SourceAcquisitionRead | None = None,
        source_processing: SourceProcessingRead | None = None,
        suspend_after_rounds: int | None = None,
    ) -> ResearchResult:
        if (
            sum(
                item is not None
                for item in (
                    checkpoint,
                    recovery,
                    source_recovery,
                    source_acquisition,
                    source_processing,
                )
            )
            > 1
        ):
            raise ValueError("choose one native continuation boundary")
        saved = (
            recovery.snapshot
            if recovery is not None
            else source_recovery.snapshot
            if source_recovery is not None
            else source_acquisition.snapshot
            if source_acquisition is not None
            else source_processing.cursor.original
            if source_processing is not None
            else None
        )
        progress = (
            checkpoint.progress if checkpoint is not None else saved.progress if saved else None
        )
        compiler = ResearchScopeCompiler(self._policy)
        reuse = (
            RetainedResearchSession(
                self._policy.retained_evidence,
                self._retained_reader,
                request.intent,
                restored=progress.retrieval if progress is not None else None,
                spend=session.spend,
                ledger=session.ledger,
            )
            if self._policy.retained_evidence is not None and self._retained_reader is not None
            else None
        )
        history = SearchHistory(
            self._search,
            session.spend,
            session.ledger,
            restored=progress.search_observations if progress is not None else (),
        )
        questions = progress.questions if progress is not None else ()
        # A resumed page is read against the same sub-questions it was first read with.
        session.reading_questions = questions
        rounds = list(progress.rounds) if progress is not None else []
        history.set_rounds(tuple(rounds))
        initial_rounds = len(rounds)
        assessment = (
            checkpoint.assessment if checkpoint is not None else saved.assessment if saved else None
        )
        # A rejected retained-only answer must seek new evidence next, not use
        # the same apparently complete assessment to skip discovery again.
        allow_retained_completion = saved.allow_retained_completion if saved else True
        plan = saved.current_plan if saved else None
        number = saved.round_number if saved else max(1, len(rounds))
        urls = saved.discovered_urls if saved else ()
        collection_stop = saved.collection_stop if saved else "frontier_empty"
        before_documents = set(saved.before_documents) if saved else set()
        before_leads = 0
        before_searches = session.spend.search_calls
        before_answers = set(saved.before_answers) if saved else set()
        assessment_context: Literal["post_collection", "retained_first"] = (
            saved.assessment_context if saved else "post_collection"
        )
        quantum_start = session.spend.fetches
        collection_leg: Literal["primary", "cited_by"] = "primary"
        collection_scope: Scope | None = None

        def source_progress() -> ResearchResult:
            return ResearchResult(
                schema="chimera.research-result/3"
                if reuse is not None
                else "chimera.research-result/2",
                status="partial",
                stop_reason="rounds_exhausted",
                harvest=self._collector.snapshot(session),
                questions=questions,
                rounds=tuple(rounds),
                unresolved=tuple(q.id for q in questions),
                answer=None,
                review=None,
                planner=self._planner.model,
                analyst=self._analyst.model,
                reviewer=self._reviewer.model,
                search_provider=self._search.identity[0],
                search_revision=self._search.identity[1],
                search_calls=session.spend.search_calls,
                search_observations=history.observations,
                retrieval=reuse.report if reuse is not None else None,
            )

        def acquisition_control(
            operation: SourceOperation, return_sequence: int, starting_fetches: int
        ) -> SourceAcquisitionSnapshot:
            policy = self._config.research_recovery
            if policy is None or policy.source_acquisition is None or run_id is None:
                raise ValueError("acquisition lost original native research policy")
            current = source_progress()
            observed = session.ledger.snapshot()[return_sequence]
            return SourceAcquisitionSnapshot(
                schema="ghimera.source-acquisition-control/1",
                run_id=run_id,
                saved_at=time.time(),
                max_capsule_bytes=policy.source_acquisition.max_capsule_bytes,
                operation_id=operation.operation_id,
                operation_sha256=hashlib.sha256(operation.model_dump_json().encode()).hexdigest(),
                return_sequence=return_sequence,
                return_sha256=hashlib.sha256(observed.model_dump_json().encode()).hexdigest(),
                request=request,
                progress=current,
                runtime=self.source_runtime(),
                session=session.acquisition_state(operation.operation_id),
                admitted_hosts=compiler.hosts,
                phase="initial_local" if plan is None else "collection",
                round_number=number,
                current_plan=plan,
                assessment=assessment,
                assessment_context=assessment_context,
                discovered_urls=urls,
                collection_stop="frontier_empty",
                before_documents=tuple(sorted(before_documents)),
                before_answers=tuple(sorted(before_answers)),
                allow_retained_completion=allow_retained_completion,
                scope=collection_scope,
                leg=collection_leg,
                quantum_start=quantum_start,
                starting_fetches=starting_fetches,
                fetch_limit=self._policy.max_pages_per_round
                if collection_leg == "primary"
                else self._policy.max_pages_per_round - (starting_fetches - quantum_start),
            )

        def source_control(starting_fetches: int, stop: str) -> SourceCompletionSnapshot:
            policy = self._config.research_recovery
            if (
                policy is None
                or policy.source_completion is None
                or run_id is None
                or plan is None
                or collection_scope is None
            ):
                raise ValueError("completed source requires native research round control")
            current = source_progress()
            return SourceCompletionSnapshot(
                schema="ghimera.source-completion-control/1",
                run_id=run_id,
                saved_at=time.time(),
                max_capsule_bytes=policy.source_completion.max_capsule_bytes,
                request=request,
                progress=current,
                runtime=self.source_runtime(),
                session=session.checkpoint_state(),
                admitted_hosts=compiler.hosts,
                round_number=number,
                current_plan=plan,
                assessment=assessment,
                assessment_context=assessment_context,
                discovered_urls=urls,
                collection_stop=stop,
                before_documents=tuple(sorted(before_documents)),
                before_answers=tuple(sorted(before_answers)),
                allow_retained_completion=allow_retained_completion,
                scope=collection_scope,
                leg=collection_leg,
                quantum_start=quantum_start,
                starting_fetches=starting_fetches,
                fetch_limit=self._policy.max_pages_per_round
                if collection_leg == "primary"
                else self._policy.max_pages_per_round - (starting_fetches - quantum_start),
            )

        source_policy = self._config.research_recovery
        completion_enabled = (
            source_policy is not None and source_policy.source_completion is not None
        )
        acquisition_enabled = (
            source_policy is not None and source_policy.source_acquisition is not None
        )

        query_enabled = source_policy is not None and source_policy.query_control is not None
        query_recovery_used = False

        def query_work(cursor: QueryCursor) -> QueryWork:
            nonlocal query_recovery_used

            def before_query(reservation: QueryReservation) -> None:
                policy = self._config.research_recovery
                if policy is None or run_id is None:
                    raise ValueError("query control requires its original durable run")
                current = source_progress()
                snapshot = ResearchQueryControlSnapshot(
                    schema="ghimera.research-control-snapshot/2",
                    run_id=run_id,
                    saved_at=time.time(),
                    max_snapshot_bytes=policy.max_snapshot_bytes,
                    request=request,
                    progress=current,
                    session=session.checkpoint_state(),
                    admitted_hosts=compiler.hosts,
                    pending_query=reservation,
                    runtime_json=record_output(self.source_runtime()),
                    round_number=cursor.round_number,
                    current_plan=plan,
                    assessment=assessment,
                    assessment_context=assessment_context,
                    discovered_urls=urls,
                    collection_stop=collection_stop,
                    before_documents=tuple(sorted(before_documents)),
                    before_answers=tuple(sorted(before_answers)),
                    allow_retained_completion=allow_retained_completion,
                    quantum_start=quantum_start,
                )
                ResearchRecoveryStore(self._config, run_id, policy).write(snapshot)

            if (
                isinstance(saved, ResearchQueryControlSnapshot)
                and not query_recovery_used
                and cursor == saved.pending_query.cursor
            ):
                if recovery is None:
                    raise ValueError("query control lost its verified native read")
                query_recovery_used = True
                ack_row = (
                    recovery.journal.rows[recovery.query_ack_sequence]
                    if recovery.query_ack_sequence is not None
                    else None
                )
                return QueryWork(
                    session.spend,
                    session.ledger,
                    cursor,
                    before_query,
                    original=saved.pending_query,
                    original_sequence=recovery.query_sequence,
                    acknowledgement=ack_row.query_ack if ack_row is not None else None,
                    acknowledgement_sequence=recovery.query_ack_sequence,
                    rerank_sequence=recovery.query_rerank_sequence,
                )
            return QueryWork(session.spend, session.ledger, cursor, before_query)

        def before_model(event: ModelEvent, model: ModelIdentity, inputs: ResearchRecord) -> None:
            policy = self._config.research_recovery
            if policy is None:
                return
            if run_id is None or not isinstance(
                inputs, (PlanningRequest, EvidenceRequest, AnswerRequest, ReviewRequest)
            ):
                raise ValueError("recovery needs an explicit run and exact native phase request")
            wire = port_input(session.spend, inputs)
            current = ResearchResult(
                schema="chimera.research-result/3"
                if reuse is not None
                else "chimera.research-result/2",
                status="partial",
                stop_reason="rounds_exhausted",
                harvest=self._collector.snapshot(session),
                questions=questions,
                rounds=tuple(rounds),
                unresolved=tuple(q.id for q in questions),
                answer=None,
                review=None,
                planner=self._planner.model,
                analyst=self._analyst.model,
                reviewer=self._reviewer.model,
                search_provider=self._search.identity[0],
                search_revision=self._search.identity[1],
                search_calls=session.spend.search_calls,
                search_observations=history.observations,
                retrieval=reuse.report if reuse is not None else None,
            )
            snapshot = ResearchControlSnapshot(
                schema="ghimera.research-control-snapshot/1",
                run_id=run_id,
                saved_at=time.time(),
                max_snapshot_bytes=policy.max_snapshot_bytes,
                request=request,
                progress=current,
                session=session.checkpoint_state(),
                admitted_hosts=compiler.hosts,
                phase=event,
                round_number=number,
                model_request=inputs,
                pending_model=ResearchPendingModel(
                    phase=event,
                    model=model,
                    input_sha256=hashlib.sha256(wire).hexdigest(),
                    input_bytes=len(wire),
                ),
                current_plan=plan,
                assessment=assessment,
                current_answer=inputs.answer if isinstance(inputs, ReviewRequest) else None,
                assessment_context=assessment_context,
                discovered_urls=urls,
                collection_stop=collection_stop,
                before_documents=tuple(sorted(before_documents)),
                before_answers=tuple(sorted(before_answers)),
                allow_retained_completion=allow_retained_completion,
            )
            ResearchRecoveryStore(self._config, run_id, policy).write(snapshot)

        calls = ModelCalls(
            session,
            self._policy,
            before_call=before_model,
            recovery=recovery if not isinstance(saved, ResearchQueryControlSnapshot) else None,
        )
        answer: AnswerDraft | None = None
        review: AnswerReview | None = None
        reason: Literal["answered", "rounds_exhausted", "failed", "saturated"] = "rounds_exhausted"
        restored_control = checkpoint if checkpoint is not None else saved
        if source_acquisition is not None and source_acquisition.snapshot.phase == "collection":
            stopped = await self._collector.process_acquisition(session, source_acquisition)
            collection_stop = stopped or collection_stop
            if stopped == "failed":
                reason = "failed"
        if restored_control is not None:
            compiler.restore_hosts(restored_control)
            answer_ready = (checkpoint is not None and checkpoint.next_action == "answer") or (
                saved is not None and saved.phase in {"answer", "review"}
            )
            if answer_ready and assessment is not None:
                try:
                    answer, review = await self._answer(
                        session,
                        request,
                        questions,
                        assessment,
                        reuse,
                        calls=calls,
                        recovered_candidate=saved.current_answer
                        if saved is not None and saved.phase == "review"
                        else None,
                    )
                    reason = "answered"
                except GhimeraRefused as exc:
                    self._refuse(session, exc.code, detail=exc.detail)
                    if isinstance(exc, UnsupportedReview):
                        review = exc.review
                    if exc.code == RefusalCode.UNSUPPORTED_ANSWER:
                        assessment = None
                        allow_retained_completion = False
                    else:
                        reason = "failed"
        if (
            isinstance(saved, ResearchQueryControlSnapshot)
            and saved.pending_query.cursor.stage == "initial_retained"
        ):
            await self._retrieve(
                session, reuse, request.intent, query_work=query_work(saved.pending_query.cursor)
            )
            saved = None
        elif (
            restored_control is None
            or isinstance(saved, SourceAcquisitionSnapshot)
            and saved.phase == "initial_local"
        ):
            try:
                await self._collector.import_local(
                    session,
                    ()
                    if source_acquisition is not None or source_processing is not None
                    else request.local_documents,
                    acquisition_control=acquisition_control if acquisition_enabled else None,
                    acquisition=source_acquisition,
                )
                await self._retrieve(
                    session,
                    reuse,
                    request.intent,
                    query_work=query_work(
                        QueryCursor(stage="initial_retained", round_number=1, query_index=0)
                    )
                    if query_enabled and reuse is not None
                    else None,
                )
            except GhimeraRefused as exc:
                self._refuse(session, exc.code, detail=exc.detail)
                reason = "failed"
        empty_rounds = 0
        added: tuple[SearchQuery, ...] = ()
        # What fitting the plan to max_queries_per_round/max_query_chars left out.
        plan_omitted: tuple[SearchQuery, ...] = ()
        added_omitted: tuple[SearchQuery, ...] = ()
        truncations: tuple[QueryTruncation, ...] = ()
        # No round ceiling: research ends on an answer, saturation or a failure.
        for number in itertools.count(initial_rounds + 1):
            if reason in {"failed", "answered", "saturated"}:
                break
            try:
                resuming_assessment = (
                    saved is not None
                    and saved.phase == "assessment"
                    and number == saved.round_number
                )
                resuming_source = (
                    isinstance(saved, (SourceCompletionSnapshot, SourceAcquisitionSnapshot))
                    and saved.phase == "collection"
                    and number == saved.round_number
                )
                resuming_query = (
                    isinstance(saved, ResearchQueryControlSnapshot) and number == saved.round_number
                )
                query_stage = (
                    saved.pending_query.cursor.stage
                    if resuming_query and isinstance(saved, ResearchQueryControlSnapshot)
                    else None
                )
                if not resuming_assessment and not resuming_source and not resuming_query:
                    if saved is None or saved.phase != "plan":
                        await self._collector.resolve_identity(session)
                    planning = (
                        saved.model_request
                        if (
                            saved is not None
                            and saved.phase == "plan"
                            and number == saved.round_number
                            and isinstance(saved.model_request, PlanningRequest)
                        )
                        else PlanningRequest(
                            intent=request.intent,
                            questions=questions,
                            documents=self._documents(session, reuse),
                            retained_sources=self._notices(reuse),
                            readings=planning_readings(self._documents(session, reuse)),
                            assessment=assessment,
                            max_questions=self._policy.max_questions,
                            max_queries=self._policy.max_queries_per_round,
                            max_query_chars=self._policy.max_query_chars,
                            graph_context=build_context(self._config, session.ledger.snapshot()),
                            languages=request.languages,
                        )
                    )
                    plan = await calls.invoke(
                        "plan",
                        self._planner.model,
                        planning,
                        self._planner.plan,
                        result_type=ResearchPlan,
                    )
                    plan, plan_omitted, truncations = self._fit_plan(
                        session, plan, request.languages
                    )
                    added_omitted = ()
                    self._validate_plan(plan, questions, planning.graph_context)
                    questions = plan.questions
                    trace = await self._trace_plan(session, plan)
                    compiler.include_reference_hosts(session.reference_hosts)
                    history.set_rounds(tuple(rounds))
                    before_documents = {doc.sha256 for doc in session.evidence_documents}
                    before_leads = len(session.followed_leads)
                    before_searches = session.spend.search_calls
                    prior_assessment = rounds[-1].assessment if rounds else assessment
                    before_answers = (
                        {
                            item.question_id
                            for item in prior_assessment.coverage
                            if item.status == "answered"
                        }
                        if prior_assessment
                        else set()
                    )
                else:
                    if plan is None:
                        raise ValueError("assessment recovery requires its original round plan")
                    # Trace was committed before this boundary. Derive native
                    # identities without appending graph nodes/edges again.
                    trace = (
                        {
                            query.content_digest(): session.graph.node(
                                "query",
                                session.graph.intent_id + ":" + query.content_digest(),
                                query.text,
                                self._planner.model.revision,
                            ).id
                            for query in plan.queries
                        }
                        if session.graph is not None
                        else {}
                    )
                if plan is not None and (
                    not resuming_assessment
                    and not resuming_source
                    and not resuming_query
                    or query_stage == "planned_retained"
                ):
                    first = (
                        saved.pending_query.cursor.query_index
                        if query_stage == "planned_retained"
                        and isinstance(saved, ResearchQueryControlSnapshot)
                        else 0
                    )
                    for query_index in range(first, len(plan.queries)):
                        query = plan.queries[query_index]
                        await self._retrieve(
                            session,
                            reuse,
                            query.text,
                            query_work=query_work(
                                QueryCursor(
                                    stage="planned_retained",
                                    round_number=number,
                                    query_index=query_index,
                                )
                            )
                            if query_enabled and reuse is not None
                            else None,
                        )
                if plan is None:
                    raise ValueError("research round requires its validated plan")
                if (
                    reuse is not None
                    and reuse.report.documents
                    and reuse.report.policy.assess_before_discovery
                    and allow_retained_completion
                    and not request.seeds
                    and not resuming_source
                    and query_stage not in {"discovery", "cited_by"}
                    and (not resuming_assessment or assessment_context == "retained_first")
                ):
                    assessment_context = "retained_first"
                    assessment = await self._assess(session, reuse, request, questions, calls=calls)
                    if questions and all(item.status == "answered" for item in assessment.coverage):
                        rounds.append(
                            ResearchRound(
                                number=number,
                                queries=plan.queries,
                                discovered_urls=(),
                                assessment=assessment,
                                collection_stop="retained_evidence",
                            )
                        )
                        self._save(
                            request,
                            session,
                            run_id,
                            compiler,
                            history,
                            questions,
                            rounds,
                            assessment,
                            suspend=suspend_after_rounds is not None
                            and len(rounds) - initial_rounds >= suspend_after_rounds,
                            reuse=reuse,
                        )
                        allow_retained_completion = False
                        answer, review = await self._answer(
                            session, request, questions, assessment, reuse, calls=calls
                        )
                        reason = "answered"
                        break
                if (
                    not resuming_source
                    and query_stage != "cited_by"
                    and (not resuming_assessment or assessment_context == "retained_first")
                ):
                    # A (question, language) pair whose planned query was omitted is
                    # already recorded on the round; no copy is added back for it.
                    added = language_queries(
                        plan.questions,
                        plan.queries + plan_omitted,
                        request.languages,
                        self._policy.max_query_chars,
                    )
                    # Language copies count against the same per-round bound.
                    added, added_omitted = balance_queries(
                        added,
                        max(0, self._policy.max_queries_per_round - len(plan.queries)),
                        request.languages,
                    )
                    if query_stage != "discovery":
                        self._journal_omitted(session, added_omitted)
                    for query in added:
                        base = next(
                            (
                                own
                                for own in plan.queries
                                if query.question_ids[0] in own.question_ids
                            ),
                            None,
                        )
                        if base is not None and base.content_digest() in trace:
                            trace[query.content_digest()] = trace[base.content_digest()]
                    if session.graph is not None:
                        # Graph discovery binds each URL to a traced plan query.
                        added = tuple(q for q in added if q.content_digest() in trace)
                    urls = await self._discover(
                        session,
                        plan.queries + added,
                        compiler,
                        trace,
                        history,
                        query_factory=query_work if query_enabled else None,
                        restored_cursor=saved.pending_query.cursor
                        if query_stage == "discovery"
                        and isinstance(saved, ResearchQueryControlSnapshot)
                        else None,
                        round_number=number,
                    )
                if (
                    number == 1
                    and not resuming_assessment
                    and not resuming_source
                    and query_stage != "cited_by"
                ):
                    allowed_seeds: list[str] = []
                    for seed in request.seeds:
                        if compiler.accept(seed):
                            allowed_seeds.append(seed)
                        else:
                            self._refuse(
                                session,
                                RefusalCode.OUT_OF_SCOPE,
                                url=seed,
                                detail="research source policy did not admit this seed URL",
                            )
                    seeds = tuple(allowed_seeds)
                    urls = tuple(dict.fromkeys(seeds + urls))
                scope = (
                    saved.scope
                    if resuming_source
                    and isinstance(saved, (SourceCompletionSnapshot, SourceAcquisitionSnapshot))
                    else compiler.scope()
                )
                collection_scope = scope
                if (
                    not resuming_source
                    and query_stage != "cited_by"
                    and (not resuming_assessment or assessment_context == "retained_first")
                ):
                    collection_stop = "frontier_empty"
                quantum_start = (
                    saved.quantum_start
                    if resuming_source
                    and isinstance(saved, (SourceCompletionSnapshot, SourceAcquisitionSnapshot))
                    else saved.quantum_start
                    if query_stage == "cited_by" and isinstance(saved, ResearchQueryControlSnapshot)
                    else session.spend.fetches
                )
                if scope is not None and (
                    not resuming_assessment or assessment_context == "retained_first"
                ):
                    collection_leg = (
                        saved.leg
                        if resuming_source
                        and isinstance(saved, (SourceCompletionSnapshot, SourceAcquisitionSnapshot))
                        else "primary"
                    )
                    if query_stage != "cited_by" and (
                        not resuming_source or collection_stop == "frontier_empty"
                    ):
                        session.reading_questions = questions
                        collection_stop = await self._collector.collect(
                            session,
                            scope,
                            () if resuming_source else urls,
                            fetch_limit=saved.fetch_limit
                            if resuming_source
                            and isinstance(
                                saved, (SourceCompletionSnapshot, SourceAcquisitionSnapshot)
                            )
                            else self._policy.max_pages_per_round,
                            allow_grade=False,
                            source_control=source_control if completion_enabled else None,
                            acquisition_control=acquisition_control
                            if acquisition_enabled
                            else None,
                            starting_fetches=saved.starting_fetches
                            if resuming_source
                            and isinstance(
                                saved, (SourceCompletionSnapshot, SourceAcquisitionSnapshot)
                            )
                            else None,
                        )
                    if collection_stop != "failed" and collection_leg == "primary":
                        cited_urls = await self._cited_by(
                            session,
                            scope,
                            questions,
                            history,
                            query_factory=query_work if query_enabled else None,
                            restored_cursor=saved.pending_query.cursor
                            if query_stage == "cited_by"
                            and isinstance(saved, ResearchQueryControlSnapshot)
                            else None,
                            round_number=number,
                        )
                        urls = tuple(dict.fromkeys(urls + cited_urls))
                        remaining = self._policy.max_pages_per_round - (
                            session.spend.fetches - quantum_start
                        )
                        if cited_urls and remaining > 0:
                            collection_leg = "cited_by"
                            collection_stop = await self._collector.collect(
                                session,
                                scope,
                                (),
                                fetch_limit=remaining,
                                allow_grade=False,
                                source_control=source_control if completion_enabled else None,
                                acquisition_control=acquisition_control
                                if acquisition_enabled
                                else None,
                            )
                if collection_stop == "failed":
                    rounds.append(
                        ResearchRound(
                            number=number,
                            queries=plan.queries,
                            discovered_urls=urls,
                            assessment=None,
                            collection_stop=collection_stop,
                        )
                    )
                    reason = "failed"
                    break
                assessment_context = "post_collection"
                assessment = await self._assess(session, reuse, request, questions, calls=calls)
                graded, informed, followed = round_readings(
                    tuple(
                        doc
                        for doc in session.evidence_documents
                        if doc.sha256 not in before_documents
                    ),
                    questions,
                    tuple(session.followed_leads[before_leads:]),
                )
                rounds.append(
                    ResearchRound(
                        number=number,
                        queries=plan.queries,
                        language_queries=added,
                        omitted_queries=plan_omitted + added_omitted,
                        truncated_queries=truncations,
                        pages_by_language=dict(
                            Counter(
                                doc.extracted.language
                                for doc in session.evidence_documents
                                if doc.sha256 not in before_documents
                            )
                        )
                        if request.languages
                        else {},
                        pages_by_grade=graded,
                        informed_questions=informed,
                        followed_leads=followed,
                        searches_made=session.spend.search_calls - before_searches,
                        discovered_urls=urls,
                        assessment=assessment,
                        collection_stop=collection_stop,
                        discovery_progress=DiscoveryProgress(
                            new_documents=len(
                                {doc.sha256 for doc in session.evidence_documents}
                                - before_documents
                            ),
                            new_answers=len(
                                {
                                    item.question_id
                                    for item in assessment.coverage
                                    if item.status == "answered"
                                }
                                - before_answers
                            ),
                        )
                        if self._config.discovery is not None
                        else None,
                    )
                )
                self._save(
                    request,
                    session,
                    run_id,
                    compiler,
                    history,
                    questions,
                    rounds,
                    assessment,
                    suspend=suspend_after_rounds is not None
                    and len(rounds) - initial_rounds >= suspend_after_rounds,
                    reuse=reuse,
                )
                if not questions or any(item.status != "answered" for item in assessment.coverage):
                    # Saturation is the mission's own stop when rounds are unbounded:
                    # configured consecutive rounds that retained no new evidence.
                    new_documents = len(
                        {doc.sha256 for doc in session.evidence_documents} - before_documents
                    )
                    empty_rounds = 0 if new_documents else empty_rounds + 1
                    if empty_rounds >= self._policy.effective_saturation_rounds:
                        reason = "saturated"
                        break
                    continue
                answer, review = await self._answer(
                    session, request, questions, assessment, reuse, calls=calls
                )
                reason = "answered"
                break
            except GhimeraRefused as exc:
                self._refuse(session, exc.code, detail=exc.detail)
                if isinstance(exc, UnsupportedReview):
                    review = exc.review
                if exc.code == RefusalCode.UNSUPPORTED_ANSWER:
                    # A subsequent plan sees a gap, not an apparently complete assessment.
                    assessment = None
                    # A refused answer is not evidence either: without this count, a reviewer
                    # that keeps refusing kept the run going for good.
                    new_documents = len(
                        {doc.sha256 for doc in session.evidence_documents} - before_documents
                    )
                    empty_rounds = 0 if new_documents else empty_rounds + 1
                    if empty_rounds >= self._policy.effective_saturation_rounds:
                        reason = "saturated"
                        break
                    continue
                reason = "failed"
                break
        unresolved = () if answer is not None else tuple(question.id for question in questions)
        stop: StopReason = (
            "goal_satisfied"
            if reason == "answered"
            else "failed"
            if reason == "failed"
            else "saturated"
            if reason == "saturated"
            else "frontier_empty"
        )
        harvest = self._collector.finish(session, stop)
        return ResearchResult(
            schema="chimera.research-result/3"
            if reuse is not None
            else "chimera.research-result/2",
            status="answered"
            if answer is not None
            else "failed"
            if reason == "failed"
            else "partial",
            stop_reason=reason,
            harvest=harvest,
            questions=questions,
            rounds=tuple(rounds),
            unresolved=unresolved,
            answer=answer,
            review=review,
            planner=self._planner.model,
            analyst=self._analyst.model,
            reviewer=self._reviewer.model,
            search_provider=self._search.identity[0],
            search_revision=self._search.identity[1],
            search_calls=session.spend.search_calls,
            search_observations=history.observations,
            retrieval=reuse.report if reuse is not None else None,
        )

    async def _cited_by(
        self,
        session: CollectionSession,
        scope: Scope,
        questions: tuple[Question, ...],
        history: SearchHistory,
        *,
        query_factory: Callable[[QueryCursor], QueryWork] | None = None,
        restored_cursor: QueryCursor | None = None,
        round_number: int = 1,
    ) -> tuple[str, ...]:
        """Query observed sources, concurrently, then score using native parent context.

        A search result is a candidate citing source, not a verified citation.
        Queries and fetches are counted in the same run spend as ordinary discovery.
        """
        policy = self._config.references
        if policy is None or not policy.discover_cited_by:
            return ()
        parents: list[tuple[Document, SearchQuery]] = []
        for source in session.evidence_documents:
            text = policy.cited_by_query_template.format(
                title=source.extracted.title[: policy.max_query_title_chars],
                url=source.url,
            )
            if len(text) > self._policy.max_query_chars:
                self._refuse(session, RefusalCode.RESEARCH_CONTRACT, url=source.url)
                continue
            if not session.claim_cited_by(source):
                references = {
                    row.sequence
                    for row in session.ledger.snapshot()
                    if row.reference_query is not None
                    and row.reference_query.source.sha256 == source.sha256
                }
                current = {
                    row.query_reservation.cursor.parent_sequence
                    for row in session.ledger.snapshot()
                    if row.query_reservation is not None
                    and row.query_reservation.cursor.stage == "cited_by"
                    and row.query_reservation.cursor.round_number == round_number
                }
                if restored_cursor is not None:
                    current.add(restored_cursor.parent_sequence)
                if query_factory is None or not references.intersection(current):
                    continue
            query = SearchQuery(
                text=text, question_ids=tuple(question.id for question in questions)
            )
            parents.append((source, query))
        semaphore = asyncio.Semaphore(self._policy.search_concurrency)

        async def search(
            source: Document, query: SearchQuery
        ) -> tuple[tuple[SearchObservation, int], ...]:
            sequences: dict[tuple[str, str], int] = {}

            def before_call(provider: GroundedSearch) -> None:
                sequence = session.ledger.next_sequence
                sequences[provider.identity] = sequence
                session.ledger.append(
                    LedgerRow(
                        sequence=sequence,
                        event="reference_query",
                        url=source.url,
                        query=query.text,
                        reason="candidate_citing_sources",
                        reference_query=ReferenceQuery(
                            schema="chimera.reference-query/1",
                            source=ReferenceSource(
                                url=source.url,
                                sha256=source.sha256,
                                text_sha256=hashlib.sha256(
                                    source.extracted.text.encode()
                                ).hexdigest(),
                            ),
                            parent_hops=session.reference_hops(source.url),
                            origin_url=session.reference_origin(source.url),
                            query=query.text,
                            provider=provider.identity[0],
                            provider_revision=provider.identity[1],
                        ),
                    )
                )

            async with semaphore:
                try:
                    observations = await history.discover_many(query, before_call=before_call)
                    return tuple(
                        (obs, sequences[(obs.provider, obs.provider_revision)])
                        for obs in observations
                    )
                except GhimeraRefused as exc:
                    self._refuse(session, exc.code, detail=exc.detail)
                    return ()

        if query_factory is None:
            completed = await asyncio.gather(
                *(search(source, query) for source, query in parents), return_exceptions=True
            )
        else:
            completed = []

            def reference_sequence(observation: SearchObservation) -> int:
                rows = session.ledger.snapshot()
                ack = rows[observation.sequence].query_ack
                if ack is None:
                    raise ValueError("cited-by recovery lost original query ACK")
                reservation = rows[ack.reservation_sequence].query_reservation
                if reservation is None or reservation.cursor.parent_sequence is None:
                    raise ValueError("cited-by recovery lost original reference cursor")
                return reservation.cursor.parent_sequence

            for index, (source, query) in enumerate(parents):
                cursor = QueryCursor(stage="cited_by", round_number=round_number, query_index=index)
                if restored_cursor is not None and index < restored_cursor.query_index:
                    query_observations = history.completed(cursor)
                    batch = tuple((obs, reference_sequence(obs)) for obs in query_observations)
                else:

                    def before_call(
                        provider: GroundedSearch,
                        current_source: Document = source,
                        current_query: SearchQuery = query,
                    ) -> None:
                        seq = session.ledger.next_sequence
                        session.ledger.append(
                            LedgerRow(
                                sequence=seq,
                                event="reference_query",
                                url=current_source.url,
                                query=current_query.text,
                                reason="candidate_citing_sources",
                                reference_query=ReferenceQuery(
                                    schema="chimera.reference-query/1",
                                    source=ReferenceSource(
                                        url=current_source.url,
                                        sha256=current_source.sha256,
                                        text_sha256=hashlib.sha256(
                                            current_source.extracted.text.encode()
                                        ).hexdigest(),
                                    ),
                                    parent_hops=session.reference_hops(current_source.url),
                                    origin_url=session.reference_origin(current_source.url),
                                    query=current_query.text,
                                    provider=provider.identity[0],
                                    provider_revision=provider.identity[1],
                                ),
                            )
                        )

                    def factory(
                        provider_index: int,
                        provider: GroundedSearch,
                        current_cursor: QueryCursor = cursor,
                    ) -> QueryWork:
                        parent_seq = (
                            restored_cursor.parent_sequence
                            if restored_cursor is not None
                            and current_cursor.query_index == restored_cursor.query_index
                            and provider_index == restored_cursor.provider_index
                            else session.ledger.next_sequence
                        )
                        return query_factory(
                            current_cursor.model_copy(
                                update={
                                    "provider_index": provider_index,
                                    "parent_sequence": parent_seq,
                                }
                            )
                        )

                    try:
                        query_observations = await history.discover_many(
                            query,
                            before_call=before_call,
                            query_factory=factory,
                            restored_cursor=restored_cursor
                            if restored_cursor is not None and index == restored_cursor.query_index
                            else None,
                        )
                    except GhimeraRefused as exc:
                        self._refuse(session, exc.code, detail=exc.detail)
                        query_observations = ()
                    batch = tuple((obs, reference_sequence(obs)) for obs in query_observations)
                completed.append(batch)
        batches: list[tuple[tuple[SearchObservation, int], ...]] = []
        for outcome in completed:
            if isinstance(outcome, BaseException):
                raise outcome
            batches.append(outcome)
        accepted: list[str] = []
        for (source, query), observations in zip(parents, batches, strict=True):
            proofs: dict[tuple[str, str], SearchReference] = {}
            for observation, sequence in observations:
                for hit in observation.response.hits:
                    try:
                        proof = SearchReference(
                            schema="chimera.search-reference/1",
                            target_url=hit.url,
                            anchor=hit.title,
                            snippet=hit.snippet,
                            provider=observation.provider,
                            provider_revision=observation.provider_revision,
                            query=query.text,
                            response_sha256=hashlib.sha256(observation.response.raw).hexdigest(),
                            query_sequence=sequence,
                        )
                    except ValidationError:
                        self._refuse(
                            session,
                            RefusalCode.OUT_OF_SCOPE,
                            url=hit.url,
                            detail="cited-by search hit failed the reference proof contract",
                        )
                        continue
                    proofs.setdefault((proof.target_url, proof.anchor), proof)
            # A bare-host title with no snippet scores on the URL's path words too;
            # the retained proof keeps the provider's original title unchanged.
            scored = {
                (url, scoring_anchor(url, anchor, proof.snippet)): proof
                for (url, anchor), proof in proofs.items()
            }
            ranked = await self._collector.score_discovery(
                session,
                source,
                tuple(LinkCandidate(url=url, anchor=anchor) for url, anchor in scored),
            )
            for scored_link in ranked[: policy.max_candidates_per_parent]:
                proof = scored[(scored_link.url, scored_link.anchor)]
                link = scored_link.model_copy(update={"anchor": proof.anchor})
                queued = await self._collector.queue_reference(
                    session,
                    source,
                    proof,
                    link,
                    scope,
                    session.reference_hops(source.url),
                    origin_url=session.reference_origin(source.url),
                )
                if queued:
                    accepted.append(link.url)
        return tuple(dict.fromkeys(accepted))
