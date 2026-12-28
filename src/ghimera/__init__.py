"""Public Ghimera exports resolve on access so specialist processes can start independently."""

from importlib import import_module
from typing import TYPE_CHECKING, Any

from ghimera._compatibility import install_aliases as _install_aliases

_install_aliases(__name__)

if TYPE_CHECKING:
    from ghimera.browser_pagination_types import BrowserPaginationAction as BrowserPaginationAction
    from ghimera.browser_tor import BrowserTorConfig as BrowserTorConfig
    from ghimera.collector import Collector as Collector
    from ghimera.config import GhimeraConfig as GhimeraConfig
    from ghimera.continuation import (
        CheckpointReceipt as CheckpointReceipt,
    )
    from ghimera.continuation import (
        ResearchSuspended as ResearchSuspended,
    )
    from ghimera.corpus import EvidenceCorpus as EvidenceCorpus
    from ghimera.corpus_config import CorpusConfig as CorpusConfig
    from ghimera.corpus_evidence import (
        CorpusEvidenceBundle as CorpusEvidenceBundle,
    )
    from ghimera.corpus_evidence import (
        CorpusEvidenceReader as CorpusEvidenceReader,
    )
    from ghimera.corpus_evidence_config import CorpusEvidenceConfig as CorpusEvidenceConfig
    from ghimera.corpus_search import CorpusLeadSearch as CorpusLeadSearch
    from ghimera.corpus_search_config import CorpusSearchConfig as CorpusSearchConfig
    from ghimera.delivery_collector import (
        DeliveryCollector as DeliveryCollector,
    )
    from ghimera.delivery_collector import (
        DeliveryHandoffCancelled as DeliveryHandoffCancelled,
    )
    from ghimera.delivery_collector import (
        DeliveryHandoffFailure as DeliveryHandoffFailure,
    )
    from ghimera.delivery_collector import (
        QueuedCollection as QueuedCollection,
    )
    from ghimera.delivery_config import (
        DeliveryOutboxConfig as DeliveryOutboxConfig,
    )
    from ghimera.delivery_config import (
        DeliveryWorkerConfig as DeliveryWorkerConfig,
    )
    from ghimera.delivery_config import (
        DirectoryDeliveryConfig as DirectoryDeliveryConfig,
    )
    from ghimera.delivery_outbox import DeliveryOutbox as DeliveryOutbox
    from ghimera.delivery_worker import DeliveryWorker as DeliveryWorker
    from ghimera.directory_delivery import DirectoryDeliverySink as DirectoryDeliverySink
    from ghimera.graph_types import (
        IdentityResolutionConfig as IdentityResolutionConfig,
    )
    from ghimera.graph_types import (
        VisualProjectionConfig as VisualProjectionConfig,
    )
    from ghimera.human_browser import BoundPageHumanSession as BoundPageHumanSession
    from ghimera.identity_resolution import (
        IdentityResolutionView as IdentityResolutionView,
    )
    from ghimera.identity_resolution import (
        resolve_identities as resolve_identities,
    )
    from ghimera.local_input_types import LocalDocumentSeed as LocalDocumentSeed
    from ghimera.loop import GoalLoop as GoalLoop
    from ghimera.models import Goal as Goal
    from ghimera.models import Harvest as Harvest
    from ghimera.models import Scope as Scope
    from ghimera.page_transcription_config import (
        PageRenderConfig as PageRenderConfig,
    )
    from ghimera.page_transcription_config import (
        PageTranscriptionConfig as PageTranscriptionConfig,
    )
    from ghimera.page_transcription_config import (
        PdfTranscriptionConfig as PdfTranscriptionConfig,
    )
    from ghimera.pdf_figure_config import PdfFigureConfig as PdfFigureConfig
    from ghimera.persistent_collector import (
        CorpusHandoffCancelled as CorpusHandoffCancelled,
    )
    from ghimera.persistent_collector import (
        CorpusHandoffFailure as CorpusHandoffFailure,
    )
    from ghimera.persistent_collector import (
        PersistentCollection as PersistentCollection,
    )
    from ghimera.persistent_collector import (
        PersistentCollector as PersistentCollector,
    )
    from ghimera.remote_delivery import (
        RemoteDeliveryConfig as RemoteDeliveryConfig,
    )
    from ghimera.remote_delivery import (
        RemoteDeliverySink as RemoteDeliverySink,
    )
    from ghimera.research_reuse import ResearchRetrievalReport as ResearchRetrievalReport
    from ghimera.research_reuse_config import ResearchReuseConfig as ResearchReuseConfig
    from ghimera.retrieval import HybridRetrievalConfig as HybridRetrievalConfig
    from ghimera.source_api import SiteApiConfig as SiteApiConfig
    from ghimera.source_api import SiteApiMapping as SiteApiMapping
    from ghimera.source_feed_config import SourceFeedConfig as SourceFeedConfig
    from ghimera.source_refresh import (
        SourceRefreshFailure as SourceRefreshFailure,
    )
    from ghimera.source_refresh import (
        SourceRefreshStore as SourceRefreshStore,
    )
    from ghimera.source_refresh_config import SourceRefreshConfig as SourceRefreshConfig
    from ghimera.source_work_config import (
        SourceFrontierConfig as SourceFrontierConfig,
    )
    from ghimera.source_work_config import (
        SourceWorkConfig as SourceWorkConfig,
    )

_EXPORTS = {
    "GhimeraConfig": "config",
    "Collector": "collector",
    "BoundPageHumanSession": "human_browser",
    "BrowserPaginationAction": "browser_pagination_types",
    "BrowserTorConfig": "browser_tor",
    "HybridRetrievalConfig": "retrieval",
    "SiteApiConfig": "source_api",
    "SiteApiMapping": "source_api",
    "IdentityResolutionConfig": "graph_types",
    "IdentityResolutionView": "identity_resolution",
    "resolve_identities": "identity_resolution",
    "VisualProjectionConfig": "graph_types",
    "PdfFigureConfig": "pdf_figure_config",
    "RemoteDeliveryConfig": "remote_delivery",
    "RemoteDeliverySink": "remote_delivery",
    "Goal": "models",
    "GoalLoop": "loop",
    "Harvest": "models",
    "Scope": "models",
    "PageRenderConfig": "page_transcription_config",
    "PageTranscriptionConfig": "page_transcription_config",
    "PdfTranscriptionConfig": "page_transcription_config",
    "LocalDocumentSeed": "local_input_types",
    "CheckpointReceipt": "continuation",
    "ResearchSuspended": "continuation",
    "EvidenceCorpus": "corpus",
    "CorpusConfig": "corpus_config",
    "CorpusEvidenceConfig": "corpus_evidence_config",
    "CorpusEvidenceBundle": "corpus_evidence",
    "CorpusEvidenceReader": "corpus_evidence",
    "ResearchReuseConfig": "research_reuse_config",
    "ResearchRetrievalReport": "research_reuse",
    "SourceFeedConfig": "source_feed_config",
    "SourceRefreshConfig": "source_refresh_config",
    "SourceRefreshStore": "source_refresh",
    "SourceRefreshFailure": "source_refresh",
    "SourceWorkConfig": "source_work_config",
    "SourceFrontierConfig": "source_work_config",
    "CorpusLeadSearch": "corpus_search",
    "CorpusSearchConfig": "corpus_search_config",
    "PersistentCollector": "persistent_collector",
    "PersistentCollection": "persistent_collector",
    "CorpusHandoffFailure": "persistent_collector",
    "CorpusHandoffCancelled": "persistent_collector",
    "DeliveryCollector": "delivery_collector",
    "QueuedCollection": "delivery_collector",
    "DeliveryOutbox": "delivery_outbox",
    "DeliveryOutboxConfig": "delivery_config",
    "DeliveryWorker": "delivery_worker",
    "DeliveryWorkerConfig": "delivery_config",
    "DirectoryDeliverySink": "directory_delivery",
    "DirectoryDeliveryConfig": "delivery_config",
    "DeliveryHandoffFailure": "delivery_collector",
    "DeliveryHandoffCancelled": "delivery_collector",
}
__all__ = list(_EXPORTS)


def __getattr__(name: str) -> Any:
    module = _EXPORTS.get(name)
    if module is None:
        raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
    exported = getattr(import_module(f".{module}", __name__), name)
    globals()[name] = exported
    return exported


def __dir__() -> list[str]:
    return sorted(set(globals()) | _EXPORTS.keys())
