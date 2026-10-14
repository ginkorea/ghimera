"""Injected collaborators, never an implicit model, transport, or platform import."""

from typing import Protocol, runtime_checkable

from ghimera.config import GhimeraConfig
from ghimera.embedding_types import EncodingBatch
from ghimera.judgment_types import ScoredNativeContext
from ghimera.model_config import EmbeddingServiceConfig
from ghimera.models import (
    Document,
    Extracted,
    Goal,
    Grade,
    Harvest,
    ModelIdentity,
    Page,
    Scope,
    Verdict,
)


class Judge(Protocol):
    @property
    def model(self) -> ModelIdentity: ...

    async def document(self, goal: Goal, document: Extracted, *, second_look: bool) -> Verdict:
        """Return a READING of the page; it guides the collection and never drops it.

        A judge may also accept ``questions`` (the research plan's sub-questions) so
        its reading can say which of them the page informs.
        """
        ...

    async def grade(self, goal: Goal, documents: tuple[Document, ...]) -> Grade: ...


@runtime_checkable
class ScoredDocumentJudge(Judge, Protocol):
    async def scored_document(
        self, goal: Goal, document: Extracted, context: ScoredNativeContext, *, second_look: bool
    ) -> Verdict: ...


class Encoder(Protocol):
    @property
    def model(self) -> ModelIdentity: ...

    async def encode(self, texts: tuple[str, ...]) -> tuple[tuple[float, ...], ...]: ...


class EvidenceEncoder(Encoder, Protocol):
    @property
    def config(self) -> EmbeddingServiceConfig: ...

    async def encode_batch(self, texts: tuple[str, ...]) -> EncodingBatch: ...


class Extractor(Protocol):
    @property
    def revision(self) -> str: ...

    def validate_config(self, config: GhimeraConfig) -> None: ...

    async def extract(self, page: Page) -> Extracted: ...


class Spider(Protocol):
    async def run(self, goal: Goal, scope: Scope) -> Harvest: ...
