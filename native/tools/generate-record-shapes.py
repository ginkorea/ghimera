#!/usr/bin/env python3
"""Write compatibility/record_shapes.inc: the shape of every record the Python version keeps, read from its own models.

Run with the Python package on the path:  python tools/generate-record-shapes.py > compatibility/record_shapes.inc
Fields stand in their declared order, because several digests are taken over that order.
Beside the names that the Python version gives its browser driver stand those of this program's own.
"""

import json
import sys

from pydantic import BaseModel
from pydantic_core import to_jsonable_python

from ghimera._compatibility import contracts
from ghimera import (
    collection_service,
    command,
    command_corpus,
    config,
    continuation,
    corpus_config,
    document_acceptance,
    embedding_types,
    encoding_reconciliation,
    journal_config,
    journal_types,
    local_input_types,
    model_reconciliation_types,
    model_types,
    model_work_types,
    models,
    query_work_types,
    research_recovery_config,
    research_recovery_types,
    research_types,
    result_archive,
    run_encoding_types,
    scoring_config,
    service_command,
    source_acquisition,
    source_completion,
    source_processing,
    source_refresh,
    source_refresh_config,
    source_work_config,
    source_work_types,
    visual_config,
    visual_model,
)

ROOTS = {
    journal_config: ["JournalConfig"],
    journal_types: ["JournalHeader", "JournalEntry", "JournalSummary"],
    config: ["GhimeraConfig"],
    continuation: ["ResearchCheckpoint", "CheckpointReceipt"],
    command: ["CommandOptions", "CredentialBindings"],
    command_corpus: ["CorpusCommandOptions", "CorpusCommandResult"],
    result_archive: ["ArchiveReceipt", "ArchiveReservation"],
    collection_service: ["ServiceRecoveryPolicy", "CollectionServiceConfig", "CollectionJob"],
    service_command: ["ServiceCommandConfig", "CorpusSearchRequest", "ModelObservationRequest", "RecoveryBoundaryRequest"],
    models: ["LedgerRow", "Page", "Goal", "ModelIdentity", "Receipt", "Harvest"],
    research_recovery_types: ["ResearchControlSnapshot", "ResearchQueryControlSnapshot", "ResearchRecoveryReceipt"],
    source_completion: ["SourceCompletionSnapshot"],
    source_acquisition: ["SourceAcquisitionSnapshot"],
    source_processing: ["SourceProcessingCursor", "SourceGraphCommit"],
    model_types: ["ModelCallEvidence"],
    model_work_types: ["ModelWorkConfig", "ModelIntent", "ModelAcknowledgement", "ModelReplay"],
    model_reconciliation_types: [
        "ModelUnknownObservation",
        "ModelReconciliationDecision",
        "ModelAttemptAuthorization",
        "ModelAttemptConsumption",
    ],
    research_recovery_config: ["ResearchRecoveryConfig"],
    embedding_types: [
        "EncodingIntent",
        "EncodingBatch",
        "EncodingCall",
        "EncodingRecoveryState",
        "EncodingRecoveryEvidence",
    ],
    encoding_reconciliation: [
        "EncodingAdmission",
        "EncodingInvocationObservation",
        "EncodingReconciliationDecision",
        "EncodingAttemptAuthorization",
    ],
    corpus_config: ["CorpusConfig"],
    scoring_config: ["ScoringConfig"],
    run_encoding_types: [
        "RunEncodingIntent",
        "RunEncodingAcknowledgement",
        "RunEncodingReplay",
        "RunEncodingScope",
    ],
    query_work_types: ["QueryReservation", "QueryAcknowledgement"],
    research_types: [
        "SearchRequest",
        "SearchResponse",
        "SearchObservation",
        "ResearchRequest",
        "PlanningRequest",
        "EvidenceRequest",
        "AnswerRequest",
        "ReviewRequest",
        "ResearchResult",
    ],
    source_refresh: ["SourceRefreshKey", "SourceRefreshRecord"],
    source_refresh_config: ["SourceRefreshConfig"],
    source_work_config: ["SourceWorkConfig"],
    source_work_types: [
        "SourceOperation",
        "RetainedSourceOperation",
        "SourceFrontierEntry",
        "LocalSourceRequest",
        "SourceRequest",
    ],
    document_acceptance: ["PdfExpectations", "PdfAcceptanceReport"],
    local_input_types: ["LocalInputConfig"],
    visual_config: ["VisualConfig"],
    visual_model: ["VisualProposal", "VisualReview"],
}
# Inside another record a recipe is kept whole and compared, never taken apart.
OPAQUE = {"GhimeraConfig"}
BOUNDS = ("ge", "gt", "le", "lt")
DRIVER, STREAM = "ghimera-devtools/1", "ghimera-devtools-response-stream/1"
OWN_NAMES = {
    ("BrowserConfig", "engine"): "devtools",
    ("HumanBrowserConfig", "adapter"): "devtools",
    ("HumanBrowserConfig", "driver_version"): DRIVER,
    ("HumanBrowserEvidence", "driver_version"): DRIVER,
    ("BrowserDownloadEvidence", "driver_version"): DRIVER,
    ("BrowserResponseEvidence", "driver_version"): DRIVER,
    ("RenderResult", "driver_revision"): DRIVER,
    ("BrowserInlineConfig", "adapter_revision"): STREAM,
    ("BrowserDownloadConfig", "adapter_revision"): STREAM,
    ("BrowserDownloadEvidence", "download_adapter_revision"): STREAM,
    ("BrowserResponseEvidence", "response_adapter_revision"): STREAM,
}
OWN_SHAPES = {
    "AssistanceDirectoryConfig": {
        "extra": "forbid",
        "fields": [["schema", {"t": "lit", "of": ["ghimera.assistance-directory/1"]}], ["directory", "str"]],
    }
}
shapes: dict[str, object] = {}
classes: dict[str, type] = {}


def bounded(kind: str, node: dict, keys: tuple[str, ...]) -> object:
    held = {key: node[key] for key in keys if node.get(key) is not None}
    return {"t": kind, **held} if held else kind


# Retain public class names used by the recorded schema.
wire_names = {current: original for original, current in contracts["names"].items()}


def model(cls: type[BaseModel], definitions: dict) -> str:
    name = wire_names.get(cls.__name__, cls.__name__)
    if classes.setdefault(name, cls) is not cls:
        name = cls.__module__.rsplit(".", 1)[-1] + "." + name
        classes[name] = cls
    if name in shapes:
        return "@" + name
    shapes[name] = None
    node = cls.__pydantic_core_schema__
    definitions = {**definitions, **{d["ref"]: d for d in node.get("definitions", ())}}
    while node["type"] != "model-fields":
        node = definitions[node["schema_ref"]] if node["type"] == "definition-ref" else node["schema"]
    fields = []
    for key, info in cls.model_fields.items():
        inner = node["fields"][key]["schema"]
        shape = kind(inner, definitions)
        if shape == "bytes" and cls.model_config.get("ser_json_bytes") != "base64":
            shape = "str"
        if own := OWN_NAMES.get((name, key)):
            shape["of"].append(own)
        entry = [info.serialization_alias or info.alias or key, shape]
        if not info.is_required():
            default = info.get_default(call_default_factory=True)
            entry.append(to_jsonable_python(default))
            if info.exclude_if is not None:
                assert info.exclude_if(default), (name, key)
                entry.append(1)
        fields.append(entry)
    shapes[name] = {"extra": cls.model_config.get("extra", "ignore"), "fields": fields}
    return "@" + name


def kind(node: dict, definitions: dict) -> object:
    t = node["type"]
    definitions = {**definitions, **{d["ref"]: d for d in node.get("definitions", ())}}
    if t == "model":
        return "any" if node["cls"].__name__ in OPAQUE else model(node["cls"], definitions)
    if t == "definition-ref":
        return kind(definitions[node["schema_ref"]], definitions)
    if t == "nullable":
        return {"t": "null", "of": kind(node["schema"], definitions)}
    if t == "str":
        return bounded("str", node, ("min_length", "max_length", "pattern"))
    if t in {"int", "float"}:
        return bounded(t, node, BOUNDS)
    if t in {"bool", "bytes", "any"}:
        return t
    if t == "literal":
        return {"t": "lit", "of": [to_jsonable_python(value) for value in node["expected"]]}
    if t == "enum":
        return {"t": "lit", "of": [to_jsonable_python(value) for value in node["members"]]}
    if t == "tuple":
        items = [kind(item, definitions) for item in node["items_schema"]]
        if "variadic_item_index" in node:
            assert len(items) == 1
            return {**({"t": "list", "of": items[0]}), **{k: node[k] for k in ("min_length", "max_length") if k in node}}
        return {"t": "tuple", "of": items}
    if t in {"list", "set", "frozenset"}:
        return {"t": "list", "of": kind(node["items_schema"], definitions)}
    if t == "union":
        return {"t": "union", "of": [kind(c[0] if isinstance(c, tuple) else c, definitions) for c in node["choices"]]}
    if t == "tagged-union":
        return {"t": "union", "of": [kind(choice, definitions) for choice in node["choices"].values()]}
    if t == "dict":
        return {"t": "dict", "of": kind(node["values_schema"], definitions)}
    if t == "none":
        return {"t": "lit", "of": [None]}
    if t in {"date", "datetime"}:
        return "str"
    if t == "url" or t == "lax-or-strict" and "Path" in repr(node):
        return "str"
    if "schema" in node:
        return kind(node["schema"], definitions)
    raise SystemExit(f"no shape for {t}: {node!r:.300}")


for module, names in ROOTS.items():
    for name in names:
        model(getattr(module, name), {})
shapes.update(OWN_SHAPES)
for entry in shapes["CommandOptions"]["fields"]:
    if entry[0] == "human_assistance":
        entry[1]["of"] = {"t": "union", "of": ["@TerminalAssistanceConfig", "@AssistanceDirectoryConfig"]}
print("// Written by tools/generate-record-shapes.py from the Python models. Do not edit.")
for name in sorted(shapes):
    # A string literal holds at most 64 KiB portably, so each model has its own.
    print(f'{{"{name}", R"~({json.dumps(shapes[name], separators=(",", ":"), ensure_ascii=False)})~"}},')
sys.stderr.write(f"{len(shapes)} shapes\n")
