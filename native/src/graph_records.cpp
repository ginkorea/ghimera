#include "graph_records.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>

#include "chars.hpp"
#include "browser_records.hpp"
#include "model_config.hpp"
#include "strict.hpp"
#include "util.hpp"

namespace ghn::graph {
namespace {

// Each line is a record: its name, then field:type in the order they are written. Types: str, text (not empty),
// reason (1 to 4096 characters), name, sha, hex32, run, date, path, any, bool, nK (whole, at least K), int, num,
// zero (0 or more), pos (over 0), unit (0 to 1), cos (-1 to 1), percent, @prefix (prefix:sha256), (a|b) one of
// these, [type] a list, [type]+ a list that is not empty, or a record. "?" may be null; "=" has a default (null,
// the first choice, 0 or empty); "~" the same, and is left out while it has it.
constexpr const char* kShapes = R"(
Region left:unit top:unit right:unit bottom:unit
Role name:name kind:name
Relation name:name predicate:name source_roles:[name]+ target_roles:[name]+ semantic:bool
IdentityResolution schema:(ghimera.identity-resolution/1) roles:[name]+ max_decisions:n1 max_members_per_decision:n2 max_evidence_per_decision:n1 max_reason_chars:n1
VisualProjection schema:(ghimera.visual-projection/1) observation_role:name evidence_rule:name max_spans_per_image:n1 max_reading_chars:n1
Graph schema:(chimera.graph-config/1) enabled:bool profile:name profile_version:text identity_namespace:text projection_mode:(research) sink_path:path max_batch_bytes:n1 max_nodes:n1 max_edges:n1 capture_semantics:bool semantic_min_confidence:unit source_audiences:[text]+ handling_labels:[text] roles:[Role]+ relations:[Relation] identity_resolution:IdentityResolution?~ visual_projection:VisualProjection?~
ReadingPage page_index:n0 start:n0 end:n1 text_sha256:sha image_sha256:sha transcription_call_sha256:sha review_call_sha256:sha
PdfReading schema:(ghimera.graph-pdf-reading/1) source_sha256:sha text_sha256:sha config_sha256:sha pages:[ReadingPage]+
RetainedOrigin schema:(ghimera.graph-retained-origin/1) document_sha256:sha corpus_id:hex32 config_sha256:sha generation:n0 bundle_sha256:sha query_sha256:sha encoding_call_sha256:sha source_mode:(retained_snapshot)= source_age:(unknown)=
VisualSpan start:n0 end:n1 quote:text basis:(image_ocr|reviewed_visual_claim) regions:[Region]+
VisualReading schema:(ghimera.graph-visual-reading/1) image_sha256:sha parent_sha256:sha parent_url:text source_url:text config_sha256:sha ocr_sha256:sha interpretation_sha256:sha? text:text spans:[VisualSpan]+ pdf_page_index:n0?~ pdf_region:Region?~
VisualAnchor reading_sha256:sha image_sha256:sha span_index:n0 regions:[Region]+
LocalInput schema:(ghimera.local-input-evidence/1) source_id:str sha256:sha size_bytes:n1 content_type:(application/pdf|application/vnd.openxmlformats-officedocument.wordprocessingml.document) policy_digest:sha reader_revision:(bounded-local-file/1)
SourceRefresh schema:(ghimera.source-refresh-use/1) policy_sha256:sha record_sha256:sha source_url:str source_sha256:sha captured_at:zero checked_at:zero observation:(conditional_304)
Node id:@ role:name kind:name identity:text label:text revision:text audiences:[text]+ handling_labels:[text] source_url:str?= content_sha256:sha?= text_sha256:sha?= text:str?= transport:any?~ local_input:LocalInput?~ source_refresh:SourceRefresh?~ human_browser:any?~ pdf_reading:PdfReading?~ retained_source:RetainedOrigin?~ visual_readings:[VisualReading]~
Evidence document_id:text document_sha256:sha text_sha256:sha start:n0 end:n1 quote:text basis:(native|reviewed_pdf_transcription|image_ocr|reviewed_visual_claim)~ page_indices:[n0]~ reading_sha256:sha?~ visual_anchor:VisualAnchor?~
HumanDecision schema:(ghimera.identity-decision/1) id:@resolution operation:(merge|split|retract) members:[text] retracts:[text] evidence:[Evidence]+ authority:text revision:text reason:text basis:(human_reviewed) valid_from:date? valid_to:date?
ModelDecision schema:(ghimera.identity-decision/2) id:@resolution operation:(merge|split|retract) members:[text] retracts:[text] evidence:[Evidence]+ authority:text revision:text reason:text basis:(model_reviewed) valid_from:date? valid_to:date? population_digest:sha proposal_digest:sha review_digest:sha proposal_call:Call review_call:Call
Edge id:@edge rule:name predicate:name source:text target:text revision:text audiences:[text]+ handling_labels:[text] confidence:unit?= evidence:[Evidence]= claim_status:(model_asserted)?~ model_request_sha256:sha?~ valid_from:str?~ valid_to:str?~
Batch schema:(chimera.graph-batch/1) run_id:run config_digest:sha sequence:n0 previous_digest:sha? nodes:[Node] edges:[Edge] identity_decisions:[Decision]~
Checkpoint sequence:n0 digest:sha
RunName run_id:run
Day day:date
Question id:text text:text
SearchQuery text:text question_ids:[text]+ graph_refs:[text]~ language:str?~
Snapshot schema:(chimera.research-graph/1) run_id:text config_digest:sha nodes:[Node] edges:[Edge] checkpoint:Checkpoint? identity_decisions:[Decision]~
ResolvedIdentity representative:text members:[text]+ decision_ids:[text] status:(reviewed_resolution|source_local)
ResolutionView schema:(ghimera.identity-resolution-view/1) as_of:date? identities:[ResolvedIdentity] active_decision_ids:[text] omitted_temporal_decisions:n0

ImageAnchor schema:(ghimera.pdf-figure-anchor/1) source_sha256:sha layout_sha256:sha page_index:n0 region:Region page_image_sha256:sha render_policy_sha256:sha crop_policy_sha256:sha
ImageCandidate url:str parent_url:str parent_sha256:sha element_index:n0 caption:str attributes:str declared_width:n0? declared_height:n0? responsive:any?~ pdf_crop:ImageAnchor?~
OcrSpan text:text confidence:percent region:Region
Ocr image_sha256:sha width:n1 height:n1 media_type:(image/png|image/jpeg|image/webp) spans:[OcrSpan] engine_revision:str language_pack_sha256:any
VisualClaim text:text regions:[Region]+
Interpretation schema:(ghimera.visual-interpretation/1) image_sha256:sha relevant:bool claims:[VisualClaim] model_id:str model_revision:str reviewer_model_id:str reviewer_model_revision:str request_sha256:sha response_sha256:sha review_request_sha256:sha review_response_sha256:sha
Image schema:(ghimera.image-evidence/1) candidate:ImageCandidate final_url:str sha256:sha raw:str ocr:Ocr config_sha256:sha interpretation:Interpretation?= relevance_reason:str

Usage prompt_tokens:n0 completion_tokens:n0 total_tokens:n0
Completion schema:(ghimera.completion-shape/1) choices:n0 model_matches:bool finish_reason:(stop|length|content_filter|tool_calls|function_call|other)? final_content:(missing|empty|present)? refusal_present:bool? reasoning_present:bool?
OutputFailure schema:(ghimera.model-output-contract/1) reason:(response_too_large|model_claimed_telemetry|unbound_graph_reference|invalid_completion_envelope|invalid_final_payload|semantic_review_normalization_failed|semantic_review_source_binding_failed)
Call schema:(chimera.model-call/1) service:Service task:(plan|assessment|answer|review|verdict|grade|semantic_extract|semantic_review|identity_propose|identity_review) prompt_revision:str request_sha256:sha response_sha256:sha response_bytes:n0 status:int? latency_seconds:zero usage:Usage? input_chars:n0 context_sha256:sha selected_spans:[any] selected_visual_citation_ids:[@cite]~ omitted_document_ids:[str] omitted_chars:n0 outcome:(success|refused|cancelled) completion:Completion?~ output_contract_failure:OutputFailure?~
Citation document_id:@doc source_url:text document_sha256:sha text_sha256:sha start:n0 end:n1 quote:text basis:(native|reviewed_pdf_transcription|image_ocr|reviewed_visual_claim)~ page_indices:[n0]~ visual_anchor:VisualAnchor?~

Definition name:name definition:reason
Verification schema:(ghimera.semantic-verification/1|ghimera.semantic-verification/2|ghimera.semantic-verification/3|ghimera.semantic-verification/4) model_role:(analyst|reviewer|judge) max_coverage_findings:n1?~ max_mentions_per_call:n1?~ max_relations_per_call:n1?~ prompt_profile:(assigned_role_checks|proposal_date_checks|independent_dimension_checks|native_quote_checks|compact_native_quote_checks)?~
Failure schema:(ghimera.semantic-failure-policy/1) action:(record_gap) allowed_refusals:[(semantic_extraction_failed|model_unavailable)]+ max_failed_windows_per_run:n1
WindowSelection schema:(ghimera.semantic-window-selection/1) strategy:(intent_ranked) max_selected_chars:n1 padding_chars:n0
Semantics schema:(ghimera.semantics/1|ghimera.semantics/2|ghimera.semantics/3|ghimera.semantics/4|ghimera.semantics/5|ghimera.semantics/6) prompt_profile:(explicit_mention_keys|native_span_keys|defined_ontology|graph_bound_native_spans|reviewed_graph_bound_native_spans)?~ model_role:(analyst|reviewer|judge) window_chars:n1 max_windows_per_document:n1 max_mentions_per_window:n1 max_relations_per_window:n1 entity_roles:[name]+ relation_rules:[name] mention_rule:name role_definitions:[Definition]~ relation_definitions:[Definition]~ verification:Verification?~ failure:Failure?~ window_selection:WindowSelection?~
Contract schema:(ghimera.semantic-graph-contract/1) graph_config_sha256:sha semantic_policy_sha256:sha roles:[Role] mention_rule:Relation relations:[Relation]
Mention key:name role:name surface:text citation_id:@cite occurrence:n0 confidence:unit
Assertion rule:name source:name target:name confidence:unit citation_ids:[@cite]+ valid_from:date? valid_to:date?
SemanticProposal mentions:[Mention] relations:[Assertion] model_call:Call?=
SelectionRef selection_sha256:sha window_index:n0
Seed start:n0 end:n0 text_sha256:sha cosine:cos reference_source_id:text reference_text_sha256:sha
Similarity schema:(chimera.similarity/1) text_sha256:sha references_sha256:sha goal_sha256:sha total_chars:n0 selected_chars:n0 omitted_chars:n0 windows:[Seed]+ links:[any] omitted_links:n0 document_cosine:cos
ScoringReading schema:(ghimera.scoring-native-reading/1) source_url:text source_sha256:sha text_sha256:sha parser_sequence:n0 parser_sha256:sha native_text:text
ScoringSource schema:(ghimera.scoring-source/1) source_url:text source_sha256:sha text_sha256:sha reading_sequence:n0 reading_sha256:sha
ScoredWindow start:n0 end:n1 text:text text_sha256:sha anchors:[Seed]+
ScoredContext schema:(ghimera.scored-native-context/1) source_url:text source_sha256:sha text_sha256:sha goal_sha256:sha references_sha256:sha scoring_sequence:n0 scoring_sha256:sha scoring_source:ScoringSource total_chars:n1 selected_chars:n1 omitted_chars:n0 windows:[ScoredWindow]+ omissions:[(max_chars|max_windows|scoring_omissions)]
Selection schema:(ghimera.semantic-selection/1) policy_sha256:sha graph_document_id:text context:ScoredContext
SemanticRefusal schema:(ghimera.semantic-refusal/1) policy_digest:sha graph_document_id:text source_url:text document_sha256:sha text_sha256:sha start:n0 end:n1 omitted_chars:n0 phase:(extract|review|projection) proposal:SemanticProposal?~ review_sequences:[n0] continued:bool selection:SelectionRef?~
Entity key:name node:Node evidence:Evidence confidence:unit
MentionVerdict key:name verdict:(supported|unsupported|ambiguous) reason:reason
RelationVerdict index:n0 verdict:(supported|unsupported|ambiguous) reason:reason
SemanticReview proposal_digest:sha mentions:[MentionVerdict] relations:[RelationVerdict] coverage:(adequate|incomplete|uncertain) coverage_reason:reason model_call:Call?=
Check verdict:(supported|unsupported|ambiguous) reason:reason
MentionChecks named_entity:Check role:Check
RelationChecks entailment:Check direction:Check validity:Check
CheckedMention key:name verdict:(supported|unsupported|ambiguous) reason:reason checks:MentionChecks
CheckedRelation index:n0 verdict:(supported|unsupported|ambiguous) reason:reason checks:RelationChecks
FactorizedSemanticReview proposal_digest:sha mentions:[CheckedMention] relations:[CheckedRelation] coverage:(adequate|incomplete|uncertain) coverage_reason:reason model_call:Call?= schema:(ghimera.semantic-review/2)
Witness surface:text citation_id:@cite occurrence:n0
OmittedMention surface:text citation_id:@cite occurrence:n0 kind:(mention) role:name reason:reason
OmittedRelation kind:(relation) rule:name source:Witness target:Witness evidence:Witness reason:reason
DateCheck asserted:bool assessment:Check?
GroundedChecks entailment:Check direction:Check validity:DateCheck
GroundedRelation index:n0 verdict:(supported|unsupported|ambiguous) reason:reason checks:GroundedChecks
GroundedSemanticReview proposal_digest:sha mentions:[CheckedMention] relations:[GroundedRelation] coverage:(adequate|incomplete|uncertain) coverage_reason:reason model_call:Call?= schema:(ghimera.semantic-review/3) coverage_findings:[Finding] dimension_response:IndependentSemanticReview?~ quote_response:QuoteEvidence?~
IndependentMention key:name reason:reason checks:MentionChecks
IndependentRelation index:n0 reason:reason checks:GroundedChecks
IndependentSemanticReview schema:(ghimera.semantic-review/5) proposal_digest:sha mentions:[IndependentMention] relations:[IndependentRelation] coverage:(adequate|incomplete|uncertain) coverage_reason:reason coverage_findings:[Finding] model_call:Call?=
QuoteTemplate quote_id:sha citation_id:@cite start:n0 end:n1 quote:text occurrence:n0
QuoteReference quote_id:sha
QuotedRelation kind:(relation) rule:name source:Witness target:Witness evidence:QuoteReference reason:reason
NativeQuotedSemanticReview schema:(ghimera.semantic-review/6) proposal_digest:sha mentions:[IndependentMention] relations:[IndependentRelation] coverage:(adequate|incomplete|uncertain) coverage_reason:reason coverage_findings:[QuotedFinding] model_call:Call?=
QuoteEvidence response:NativeQuotedSemanticReview templates:[QuoteTemplate]+
ReviewSelection schema:(ghimera.review-selection/1) mention_keys:[name] relation_indices:[n0] coverage:bool
ReviewPart selection:ReviewSelection review:GroundedSemanticReview
BatchedSemanticReview proposal_digest:sha mentions:[CheckedMention] relations:[GroundedRelation] coverage:(adequate|incomplete|uncertain) coverage_reason:reason model_call:Call?= schema:(ghimera.semantic-review/4) coverage_findings:[Finding] parts:[ReviewPart]+
MentionExclusion key:name reason:(native_span_missing|unknown_role|citation_mismatch|review_unsupported|review_ambiguous|endpoint_quarantined|unknown_relation|endpoint_role_mismatch)
RelationExclusion index:n0 reason:(native_span_missing|unknown_role|citation_mismatch|review_unsupported|review_ambiguous|endpoint_quarantined|unknown_relation|endpoint_role_mismatch)
SemanticWindow schema:(ghimera.semantic-window/1|ghimera.semantic-window/2) policy_digest:sha source_url:text document_sha256:sha text_sha256:sha graph_document_id:text start:n0 end:n1 omitted_chars:n0 proposal:SemanticProposal selection:SelectionRef?~ entities:[Entity] nodes:[Node] edges:[Edge] held_edges:[Edge] review:Review?~ excluded_mentions:[MentionExclusion]~ excluded_relations:[RelationExclusion]~

IdentityPlanning schema:(ghimera.identity-planning/1) candidate_strategy:(exact_surface_and_role) alias_rules:[name] exclusive_relations:[name] unknown_time_policy:(report_possible|skip) max_groups:n1 max_members_per_group:n2 max_disputes:n1 max_pair_checks:n1
IdentityGroup id:@identity role:name node_ids:[text]+ bases:[(exact_surface_and_role|model_asserted_alias)]+ alias_relation_ids:[text] status:(unresolved)
Dispute id:@dispute rule:name subject_reference:text left_relation_id:text right_relation_id:text basis:(known_overlap|unknown_time) status:(unresolved)
IdentityView schema:(ghimera.identity-view/1) policy_digest:sha scope:(selected_planning_population) groups:[IdentityGroup] disputes:[Dispute] omitted_groups:n0 omitted_members:n0 omitted_disputes:n0 examined_pairs:n0 omitted_pairs:n0 cross_role_aliases:n0
GraphPlanning schema:(ghimera.graph-planning/1|ghimera.graph-planning/2|ghimera.graph-planning/3|ghimera.graph-planning/4|ghimera.graph-planning/5) entity_roles:[name]+ relation_rules:[name] selection:(newest_first|identity_first) max_entities:n1 max_relations:n1 max_evidence_chars:n1 max_context_chars:n500 max_gaps:n0~ identity:IdentityPlanning?~ resolved_as_of:date?~
PlanningSource document_id:text source_url:text document_sha256:sha text_sha256:sha
PlanningEntity node:Node evidence:Evidence confidence:unit
CoverageGap id:@gap source:PlanningSource start:n0 end:n1 coverage:(adequate|incomplete|uncertain) coverage_reason:reason coverage_findings:[Finding]~ excluded_mentions:n0 excluded_relations:n0 held_edges:n0 omitted_chars:n0 review_request_sha256:sha review_model_id:text review_model_revision:text selection:Selection?~
RefusalGap kind:(semantic_refusal) id:@gap source:PlanningSource start:n0 end:n1 omitted_chars:n0 refusal:text phase:(extract|review|projection) observation_sequence:n0 refusal_digest:sha proposal_digest:sha? review_sequences:[n0] continued:bool selection:Selection?~
SelectionGap kind:(semantic_selection) id:@gap source:PlanningSource start:n0 end:n1 omitted_chars:n1 selection:Selection
Population entities:[PlanningEntity] relations:[Edge] sources:[PlanningSource] gaps:[Gap]~ decisions:[Decision]~
PlanningGraph schema:(ghimera.planning-graph/1|ghimera.planning-graph/2|ghimera.planning-graph/3|ghimera.planning-graph/4|ghimera.planning-graph/5) policy_digest:sha population_digest:sha entities:[PlanningEntity] relations:[Edge] sources:[PlanningSource] omitted_entities:n0 omitted_relations:n0 omitted_evidence_chars:n0 gaps:[Gap]~ omitted_gaps:n0~ identity:IdentityView?~ resolved:ResolutionView?~ resolution_history:[Decision]~ omitted_resolution_decisions:n0~

IdentityAutomation schema:(ghimera.identity-automation/1) roles:[name]+ proposer_role:(analyst|planner) reviewer_role:(reviewer) require_distinct_models:bool max_mentions:n2 max_pairs_per_pass:n1 max_context_chars:n1 max_evidence_chars:n1 max_reason_chars:n1 as_of:date?
IdentityMention node_id:text role:name surface:text evidence:Evidence context:Evidence
IdentityPair id:sha members:[text]+
IdentityRequest schema:(ghimera.identity-proposal-request/1) intent:text run_id:text policy_digest:sha population_digest:sha history_digest:sha history:[Decision] checkpoint:Checkpoint? mentions:[IdentityMention] pairs:[IdentityPair] omitted_mentions:n0 omitted_pairs:n0
Hypothesis pair_id:sha operation:(merge|split|unresolved) evidence:[Evidence] reason:text valid_from:date? valid_to:date?
IdentityProposal schema:(ghimera.identity-proposal/1) request_digest:sha hypotheses:[Hypothesis] model_call:Call?=
IdentityReviewRequest schema:(ghimera.identity-review-request/1) request:IdentityRequest proposal:IdentityProposal
IdentityAssessment pair_id:sha identity:(supported|unsupported|ambiguous) role_compatibility:(supported|unsupported|ambiguous) temporal:(supported|unsupported|ambiguous) evidence:[Evidence] reason:text
IdentityReview schema:(ghimera.identity-review/1) proposal_digest:sha assessments:[IdentityAssessment] model_call:Call?=
IdentityObservation schema:(ghimera.identity-observation/1) request:IdentityRequest proposal:IdentityProposal review:IdentityReview decisions:[ModelDecision] checkpoint:Checkpoint? withheld_pairs:n0
IdentityHistory schema:(ghimera.identity-history/1) run_id:text policy_digest:sha graph_config_digest:sha checkpoint:Checkpoint? decisions:[Decision]

ModelResults schema:(ghimera.model-results/1) max_result_bytes:n1
ModelWork schema:(ghimera.model-work/1) uncertain_policy:(hold) results:ModelResults?~
ModelIdentity model_id:text revision:text location:(self_hosted|external|test_double)
ModelIntent schema:(ghimera.model-intent/1) phase:text input_scope:(port_input|wire_request) input_sha256:sha input_bytes:n0 judge_reservation:n1
StoredOutput schema:(ghimera.model-stored-output/1) body_base64:str wire:any?~
ModelAck schema:(ghimera.model-ack/1) intent_sequence:n0 outcome:(returned|refused|cancelled|failed) output_scope:(port_output|wire_response)? output_sha256:sha? output_bytes:n0? refused_call:Call?~ stored_output:StoredOutput?~
Row sequence:n0 event:text url:str?= route:str?= status:int?= bytes_read:n0= latency_seconds:zero= refusal:text?= reason:str detail:text?~ transport:any?= model:any?= query:str?= search_response_sha256:sha?~ model_call:Call?= model_intent:ModelIntent?~ model_ack:ModelAck?~ query_reservation:any?~ query_ack:any?~ model_replay:any?~ rerank_reservation:any?~ model_decision:any?~ model_attempt:any?~ extraction:any?= extraction_attempt:any?~ document_parse:any?= source_feed:any?~ dedup:any?= transcription_call:any?~ content_drift:any?= rendered:any?= encoding_call:any?= run_encoding_intent:any?~ run_encoding_ack:any?~ run_encoding_sequence:n0?~ run_encoding_replay:any?~ similarity:Similarity?= scoring_source:ScoringSource?~ source_acquisition:any?~ scoring_reading:ScoringReading?~ judgment_context:any?~ document_judgment:any?~ semantic_selection:Selection?~ intent_reference:any?~ reference:any?= reference_query:any?= source_session:any?= source_refresh:any?~ challenge:any?~ challenge_use:any?~ local_input:any?~ semantic_window:SemanticWindow?~ semantic_refusal:SemanticRefusal?~ semantic_review:Review?~ semantic_review_selection:ReviewSelection?~ planning_graph:PlanningGraph?~ identity_request:IdentityRequest?~ identity_proposal:IdentityProposal?~ identity_review:IdentityReview?~ identity_observation:IdentityObservation?~ identity_history:IdentityHistory?~ human_browser:any?~ human_assistance:[any]~ browser_action:any?~ retained_source:RetainedOrigin?~ retained_failure:RetainedOrigin?~
)";

// Which record a value is, by the field that says so ("-" when it is absent).
const std::map<std::string, std::pair<std::string, std::map<std::string, std::string>>> kUnions = {
    {"Decision", {"basis", {{"human_reviewed", "HumanDecision"}, {"model_reviewed", "ModelDecision"}}}},
    {"Finding", {"kind", {{"mention", "OmittedMention"}, {"relation", "OmittedRelation"}}}},
    {"QuotedFinding", {"kind", {{"mention", "OmittedMention"}, {"relation", "QuotedRelation"}}}},
    {"Gap", {"kind", {{"-", "CoverageGap"}, {"semantic_refusal", "RefusalGap"}, {"semantic_selection", "SelectionGap"}}}},
    {"Review", {"schema", {{"-", "SemanticReview"}, {"ghimera.semantic-review/2", "FactorizedSemanticReview"},
                           {"ghimera.semantic-review/3", "GroundedSemanticReview"}, {"ghimera.semantic-review/4", "BatchedSemanticReview"}}}}};

// Settings of older recipes that no longer exist, refused by name.
const std::map<std::string, std::vector<std::string>> kRemoved = {
    {"Semantics", {"max_calls_per_run"}},
    {"Verification", {"max_calls_per_run"}},
    {"IdentityAutomation", {"max_proposal_calls", "max_review_calls"}},
    {"ModelWork", {"max_unanswered_calls", "max_input_bytes"}},
    {"ModelResults", {"max_total_result_bytes"}}};

struct Type {
    enum Kind { any, str, name, id, hex, run, date, path, whole, real, flag, choice, list, record } kind = any;
    std::string of;                    // an id's prefix, a record's name
    std::vector<std::string> choices;
    std::shared_ptr<Type> item;
    long long least = LLONG_MIN;       // for texts: characters
    long long most = LLONG_MAX;
    double low = -HUGE_VAL, high = HUGE_VAL;
    bool open = false, nullable = false;
};
struct Field {
    std::string name;
    Type type;
    bool has_default = false, hidden = false;
};

Type parse_type(std::string text) {
    Type t;
    if (ends_with(text, "?")) t.nullable = true, text.pop_back();
    const auto real = [&](double low, double high, bool open = false) { t.kind = Type::real, t.low = low, t.high = high, t.open = open; };
    if (text[0] == '[') {
        t.kind = Type::list;
        t.least = ends_with(text, "+") ? 1 : 0;
        const auto end = text.rfind(']');
        t.item = std::make_shared<Type>(parse_type(text.substr(1, end - 1)));
    } else if (text[0] == '(') t.kind = Type::choice, t.choices = split(text.substr(1, text.size() - 2), '|');
    else if (text[0] == '@') t.kind = Type::id, t.of = text.substr(1);
    else if (text == "str") t.kind = Type::str, t.least = 0;
    else if (text == "text") t.kind = Type::str, t.least = 1;
    else if (text == "reason") t.kind = Type::str, t.least = 1, t.most = 4096;
    else if (text == "sha") t.kind = Type::hex, t.least = 64;
    else if (text == "hex32") t.kind = Type::hex, t.least = 32;
    else if (text == "name") t.kind = Type::name;
    else if (text == "run") t.kind = Type::run;
    else if (text == "date") t.kind = Type::date;
    else if (text == "path") t.kind = Type::path;
    else if (text == "bool") t.kind = Type::flag;
    else if (text == "int") t.kind = Type::whole;
    else if (text == "zero") real(0, HUGE_VAL);
    else if (text == "pos") real(0, HUGE_VAL, true);
    else if (text == "unit") real(0, 1);
    else if (text == "cos") real(-1, 1);
    else if (text == "percent") real(0, 100);
    else if (text[0] == 'n') t.kind = Type::whole, t.least = std::stoll(text.substr(1));
    else if (text != "any") t.kind = Type::record, t.of = text;
    return t;
}

const std::map<std::string, std::vector<Field>>& shapes() {
    static const auto* built = [] {
        auto* all = new std::map<std::string, std::vector<Field>>;
        std::istringstream lines(kShapes);
        for (std::string line; std::getline(lines, line);) {
            const auto words = py_split(line);
            for (size_t i = 1; i < words.size(); ++i) {
                Field f;
                const auto colon = words[i].find(':');
                f.name = words[i].substr(0, colon);
                std::string type = words[i].substr(colon + 1);
                f.hidden = type.back() == '~';
                f.has_default = f.hidden || type.back() == '=';
                if (f.has_default) type.pop_back();
                f.type = parse_type(type);
                (*all)[words[0]].push_back(std::move(f));
            }
        }
        return all;
    }();
    return *built;
}

Value default_of(const Type& t) {
    if (t.nullable) return {};
    switch (t.kind) {
        case Type::choice: return t.choices[0];
        case Type::list: return Value::array();
        case Type::real: return 0.0;
        default: return 0;
    }
}

bool hex_digits(const std::string& s, size_t n) {
    return s.size() == n && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool lower_name(const std::string& s) {
    return !s.empty() && s[0] >= 'a' && s[0] <= 'z' && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}
bool run_name(const std::string& s) {
    return !s.empty() && isalnum(static_cast<unsigned char>(s[0])) && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return c < 128 && (isalnum(c) || c == '.' || c == '_' || c == '-');
    });
}
bool calendar_date(const std::string& s) {
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
    for (size_t i = 0; i < 10; ++i)
        if (i != 4 && i != 7 && !isdigit(static_cast<unsigned char>(s[i]))) return false;
    const std::chrono::year_month_day day{std::chrono::year(std::stoi(s.substr(0, 4))), std::chrono::month(std::stoul(s.substr(5, 2))),
                                          std::chrono::day(std::stoul(s.substr(8, 2)))};
    return day.ok() && s.substr(0, 4) != "0000";
}
std::string plain_path(const std::string& path) {
    std::string out = starts_with(path, "/") ? "/" : "";
    for (const auto& part : split(path, '/'))
        if (!part.empty() && part != ".") out += (out.empty() || out == "/" ? "" : "/") + part;
    return out.empty() ? "." : out;
}

void check(const std::string& type, const Value& v, const std::string& where);

Value read(const Type& t, const Value& raw, const std::string& where) {
    if (raw.is_null() && t.nullable) return {};
    const auto text = [&]() -> const std::string& {
        if (!raw.is_string()) strict::refuse(where, "is text");
        return raw.as_string();
    };
    switch (t.kind) {
        case Type::any: return raw;
        case Type::str:
            if (const auto n = static_cast<long long>(py_len(text())); n < t.least) strict::refuse(where, "is empty");
            else if (n > t.most) strict::refuse(where, "is longer than " + std::to_string(t.most) + " characters");
            return raw;
        case Type::name:
            if (!lower_name(text())) strict::refuse(where, "is a name of small letters, digits, - and _");
            return raw;
        case Type::id: {
            const auto colon = text().rfind(':');
            const std::string prefix = colon == std::string::npos ? "" : raw.as_string().substr(0, colon);
            if (!(t.of.empty() ? lower_name(prefix) : prefix == t.of) || !hex_digits(raw.as_string().substr(colon + 1), 64))
                strict::refuse(where, "is " + (t.of.empty() ? "a role" : t.of) + ": and a sha256");
            return raw;
        }
        case Type::hex:
            if (!hex_digits(text(), static_cast<size_t>(t.least))) strict::refuse(where, "is " + std::to_string(t.least) + " hexadecimal digits");
            return raw;
        case Type::run:
            if (!run_name(text())) strict::refuse(where, "is a run name of letters, digits, . _ and -");
            return raw;
        case Type::date:
            if (!calendar_date(text())) strict::refuse(where, "is a date as YYYY-MM-DD");
            return raw;
        case Type::path: return plain_path(text());
        case Type::flag:
            if (!raw.is_bool()) strict::refuse(where, "is true or false");
            return raw;
        case Type::whole:
            if (!raw.is_int()) strict::refuse(where, "is a whole number");
            if (raw.as_int() < t.least) strict::refuse(where, "is at least " + std::to_string(t.least));
            return raw;
        case Type::real: {
            if (!raw.is_number()) strict::refuse(where, "is a number");
            const double d = raw.as_number();
            if (!std::isfinite(d) || d < t.low || d > t.high || (t.open && d <= t.low)) strict::refuse(where, "is out of bounds");
            return d;
        }
        case Type::choice:
            if (!contains(t.choices, text())) strict::refuse(where, "is one of " + join(t.choices, ", "));
            return raw;
        case Type::list: {
            if (!raw.is_array()) strict::refuse(where, "is a list");
            if (raw.size() < static_cast<size_t>(t.least)) strict::refuse(where, "is empty");
            Value out = Value::array();
            for (size_t i = 0; i < raw.size(); ++i) out.push(read(*t.item, raw.as_array()[i], where + "[" + std::to_string(i) + "]"));
            return out;
        }
        case Type::record: return record(t.of, raw, where);
    }
    return {};
}

}  // namespace

Value record(const std::string& type, const Value& raw, const std::string& where) {
    if (!raw.is_object()) strict::refuse(where, "is a table");
    if (type == "Service") return ai::read_model_service(raw, where).record;
    if (const auto u = kUnions.find(type); u != kUnions.end()) {
        const auto& [field, kinds] = u->second;
        const auto found = kinds.find(has(raw, field) && at(raw, field).is_string() ? str(raw, field) : "-");
        if (found == kinds.end()) strict::refuse(where + "." + field, "names no known kind of record");
        return record(found->second, raw, where);
    }
    if (const auto gone = kRemoved.find(type); gone != kRemoved.end())
        for (const auto& key : gone->second)
            if (raw.has(key)) strict::refuse(where + "." + key, "was removed: a run has no ceilings any more; delete the setting");
    const auto& fields = shapes().at(type);
    for (const auto& [key, value] : raw.members())
        if (std::none_of(fields.begin(), fields.end(), [&](const Field& f) { return f.name == key; }))
            strict::refuse(where + "." + key, "is not a field here (extra fields are refused)");
    Value out = Value::object();
    for (const auto& f : fields) {
        const Value* given = raw.find(f.name);
        if (!given && !f.has_default) strict::refuse(where + "." + f.name, "is required");
        Value value = given ? read(f.type, *given, where + "." + f.name) : default_of(f.type);
        if (!f.hidden || !(value == default_of(f.type))) out.set(f.name, std::move(value));
    }
    check(type, out, where);
    return out;
}

std::string base64(const std::string& bytes) {
    std::string out(4 * ((bytes.size() + 2) / 3) + 1, '\0');
    out.resize(static_cast<size_t>(EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()))));
    return out;
}
std::string base64_decode(const std::string& text) {
    std::string out(text.size() / 4 * 3 + 1, '\0');
    const int n = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(text.data()), static_cast<int>(text.size()));
    if (n < 0) throw SpecError("retained bytes require canonical base64");
    out.resize(static_cast<size_t>(n) - (ends_with(text, "==") ? 2 : ends_with(text, "=") ? 1 : 0));
    if (base64(out) != text) throw SpecError("retained bytes require canonical base64");
    return out;
}

std::string canonical(const Value& value) { return json::dump(value, {.sort_keys = true}); }
std::string digest(const Value& value) { return sha256_hex(canonical(value)); }

namespace {
// As pydantic writes a number: fixed from 0.00001, and exponents without a leading zero.
std::string wire_number(double d) {
    std::string s = json::python_float(d);
    const auto e = s.find('e');
    if (e == std::string::npos) return s;
    std::string mantissa = s.substr(0, e), sign = mantissa[0] == '-' ? "-" : "";
    int power = std::stoi(s.substr(e + 1));
    if (power != -5) return mantissa + (power < 0 ? "e" : "e+") + std::to_string(power);
    std::string digits;
    for (const char c : mantissa)
        if (isdigit(static_cast<unsigned char>(c))) digits += c;
    return sign + "0.0000" + digits;
}
void wire_into(std::string& out, const Value& v) {
    if (v.is_array()) {
        out += '[';
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) out += ',';
            wire_into(out, v.as_array()[i]);
        }
        out += ']';
    } else if (v.is_object()) {
        out += '{';
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) out += ',';
            out += json::quote(v.members()[i].first) + ":";
            wire_into(out, v.members()[i].second);
        }
        out += '}';
    } else if (v.kind() == Value::Kind::Float) out += wire_number(v.as_number());
    else out += json::dump(v);
}
}  // namespace

std::string wire(const Value& value) {
    std::string out;
    wire_into(out, value);
    return out;
}
std::string wire_digest(const Value& value) { return sha256_hex(wire(value)); }

Value sealed(const std::string& type, const std::string& prefix, Value fields) {
    fields.set("id", prefix + ":" + std::string(64, '0'));
    Value value = record(type, fields);
    value.set("id", prefix + ":" + digest(value));
    return value;
}
bool sealed_right(const std::string& prefix, const Value& value) {
    return str(value, "id") == prefix + ":" + digest(with(value, "id", prefix + ":" + std::string(64, '0')));
}

const Value& at(const Value& value, std::string_view key) {
    static const Value none;
    const Value* found = value.is_object() ? value.find(std::string(key)) : nullptr;
    return found ? *found : none;
}
bool has(const Value& value, std::string_view key) { return !at(value, key).is_null(); }
const std::string& str(const Value& value, std::string_view key) {
    static const std::string none;
    const Value& found = at(value, key);
    return found.is_string() ? found.as_string() : none;
}
long long num(const Value& value, std::string_view key) {
    const Value& found = at(value, key);
    return found.is_int() ? found.as_int() : 0;
}
const Array& list(const Value& value, std::string_view key) {
    static const Array none;
    const Value& found = at(value, key);
    return found.is_array() ? found.as_array() : none;
}
std::vector<std::string> strings(const Value& value, std::string_view key) {
    std::vector<std::string> out;
    for (const auto& item : list(value, key)) out.push_back(item.as_string());
    return out;
}
Value object(std::initializer_list<json::Member> members) {
    Value out = Value::object();
    for (const auto& [key, value] : members) out.set(key, value);
    return out;
}
Value with(Value value, const std::string& key, Value field) {
    value.set(key, std::move(field));
    return value;
}
bool contains(const std::vector<std::string>& values, const std::string& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}
bool subset(const std::vector<std::string>& part, const std::vector<std::string>& whole) {
    return std::all_of(part.begin(), part.end(), [&](const auto& s) { return contains(whole, s); });
}

std::string document_identity(const Value& node) {
    const auto& url = str(node, "source_url");
    std::string identity = std::to_string(py_len(url)) + ":" + url + ":" + str(node, "content_sha256") + ":" + str(node, "text_sha256") + ":" + str(node, "revision");
    if (const auto& b = at(node, "human_browser"); !b.is_null()) identity += ":" + str(b, "acquisition") + ":" + str(b, "capture_id");
    if (has(node, "pdf_reading")) identity += ":" + digest(at(node, "pdf_reading"));
    if (has(node, "retained_source")) identity += ":" + digest(at(node, "retained_source"));
    if (has(node, "source_refresh")) identity += ":" + wire_digest(at(node, "source_refresh"));
    if (const auto& pictures = list(node, "visual_readings"); !pictures.empty()) {
        identity += ":visual";
        for (const auto& reading : pictures) identity += ":" + digest(reading);
    }
    return identity;
}

namespace {
bool reading_fits(const Value& pdf, const std::string& text) {
    const Chars chars(text);
    const auto& pages = list(pdf, "pages");
    return str(pdf, "text_sha256") == sha256_hex(text) && num(pages.back(), "end") == static_cast<long long>(chars.size()) &&
           std::all_of(pages.begin(), pages.end(), [&](const Value& page) {
               const auto start = static_cast<size_t>(num(page, "start"));
               return str(page, "text_sha256") == sha256_hex(chars.slice(start, static_cast<size_t>(num(page, "end")))) &&
                      (!num(page, "page_index") || chars.slice(start - 2, start) == "\n\n");
           });
}
}  // namespace

Value text_evidence(const std::string& document_id, const std::string& document_sha256, const std::string& text,
                    size_t start, size_t end, const Value& pdf_reading) {
    const Chars chars(text);
    if (start >= end || end > chars.size()) throw SpecError("graph evidence requires a span within its selected reading");
    Value out = object({{"document_id", document_id}, {"document_sha256", document_sha256}, {"text_sha256", sha256_hex(text)},
                        {"start", start}, {"end", end}, {"quote", chars.slice(start, end)}});
    if (!pdf_reading.is_null()) {
        if (str(pdf_reading, "source_sha256") != document_sha256) throw SpecError("graph evidence reading belongs to a different original");
        if (!reading_fits(pdf_reading, text)) throw SpecError("graph reading must bind the exact selected text and page spans");
        Value pages = Value::array();
        for (const auto& page : list(pdf_reading, "pages"))
            if (static_cast<long long>(start) < num(page, "end") && static_cast<long long>(end) > num(page, "start")) pages.push(at(page, "page_index"));
        out.set("basis", "reviewed_pdf_transcription");
        out.set("page_indices", pages);
        out.set("reading_sha256", digest(pdf_reading));
    }
    return record("Evidence", out);
}

Value picture_evidence(const std::string& document_id, const Value& reading, size_t index) {
    const auto& spans = list(reading, "spans");
    if (index >= spans.size()) throw SpecError("visual span is outside the retained reading");
    const Value& span = spans[index];
    Value pages = Value::array();
    if (has(reading, "pdf_page_index")) pages.push(at(reading, "pdf_page_index"));
    return record("Evidence", object({{"document_id", document_id}, {"document_sha256", at(reading, "parent_sha256")},
        {"text_sha256", sha256_hex(str(reading, "text"))}, {"start", at(span, "start")}, {"end", at(span, "end")},
        {"quote", at(span, "quote")}, {"basis", at(span, "basis")}, {"page_indices", pages},
        {"visual_anchor", object({{"reading_sha256", digest(reading)}, {"image_sha256", at(reading, "image_sha256")},
                                  {"span_index", index}, {"regions", at(span, "regions")}})}}));
}

bool evidence_matches(const Value& evidence, const Value& document) {
    if (str(document, "role") != "document" || !has(document, "text") || !has(document, "content_sha256")) return false;
    try {
        if (const auto& anchor = at(evidence, "visual_anchor"); !anchor.is_null()) {
            for (const auto& reading : list(document, "visual_readings"))
                if (digest(reading) == str(anchor, "reading_sha256"))
                    return str(reading, "parent_sha256") == str(document, "content_sha256") &&
                           evidence == picture_evidence(str(evidence, "document_id"), reading, static_cast<size_t>(num(anchor, "span_index")));
            return false;
        }
        return evidence == text_evidence(str(evidence, "document_id"), str(document, "content_sha256"), str(document, "text"),
                                         static_cast<size_t>(num(evidence, "start")), static_cast<size_t>(num(evidence, "end")), at(document, "pdf_reading"));
    } catch (const SpecError&) {
        return false;
    }
}

namespace {

std::vector<std::string> field_of(const Array& items, const std::string& key) {
    std::vector<std::string> out;
    for (const auto& item : items) out.push_back(at(item, key).is_int() ? std::to_string(num(item, key)) : str(item, key));
    return out;
}
std::vector<std::string> digests(const Array& items) {
    std::vector<std::string> out;
    for (const auto& item : items) out.push_back(digest(item));
    return out;
}
std::vector<long long> numbers(const Value& v, const std::string& key) {
    std::vector<long long> out;
    for (const auto& item : list(v, key)) out.push_back(item.as_int());
    return out;
}
bool rising(const std::vector<long long>& values) {
    return std::is_sorted(values.begin(), values.end()) && distinct(values);
}
bool blank(const std::string& s) { return py_strip(s).empty(); }
bool dates_reversed(const Value& v) {
    return has(v, "valid_from") && has(v, "valid_to") && str(v, "valid_from") > str(v, "valid_to");
}
bool call_done(const Value& call, const std::string& task) { return str(call, "task") == task && str(call, "outcome") == "success"; }

std::string combined(std::initializer_list<const Value*> checks) {
    std::string verdict = "supported";
    for (const Value* c : checks) {
        if (c->is_null()) continue;
        if (str(*c, "verdict") == "unsupported") return "unsupported";
        if (str(*c, "verdict") == "ambiguous") verdict = "ambiguous";
    }
    return verdict;
}

using Need = std::function<void(bool, const char*)>;

const std::map<std::string, void (*)(const Value&, const Need&)>& checks() {
    static const std::map<std::string, void (*)(const Value&, const Need&)> all = {
        {"Region", [](const Value& v, const Need& need) {
            need(at(v, "left").as_number() < at(v, "right").as_number() && at(v, "top").as_number() < at(v, "bottom").as_number(), "region must have positive area");
        }},
        {"IdentityResolution", [](const Value& v, const Need& need) {
            const auto roles = strings(v, "roles");
            need(distinct(roles) && !contains(roles, "intent") && !contains(roles, "source") && !contains(roles, "document"),
                 "resolution requires distinct source-local entity roles");
        }},
        {"Graph", [](const Value& v, const Need& need) {
            const auto roles = field_of(list(v, "roles"), "name"), rules = field_of(list(v, "relations"), "name");
            need(!has(v, "identity_resolution") || subset(strings(at(v, "identity_resolution"), "roles"), roles), "identity resolution names an unknown graph role");
            need(distinct(roles) && subset({"intent", "source", "document"}, roles), "graph requires unique intent/source/document roles");
            need(distinct(rules) && subset({"discovered", "retrieved"}, rules), "graph requires unique discovered/retrieved rules");
            for (const auto& rule : list(v, "relations")) {
                const auto from = strings(rule, "source_roles"), to = strings(rule, "target_roles");
                const auto& name = str(rule, "name");
                need(subset(from, roles) && subset(to, roles), "relation names an unknown endpoint role");
                need(!at(rule, "semantic").as_bool() || (name != "discovered" && name != "retrieved"), "discovery/retrieval are trace, not semantic claims");
                need(name != "discovered" || (contains(from, "source") && subset({"intent", "document"}, to)), "discovered rule must support source to intent/document");
                need(name != "retrieved" || (contains(from, "document") && contains(to, "source")), "retrieved rule must support document to source");
            }
            if (const auto& visual = at(v, "visual_projection"); !visual.is_null()) {
                const auto& role = str(visual, "observation_role");
                bool traced = false;
                for (const auto& rule : list(v, "relations"))
                    traced |= str(rule, "name") == str(visual, "evidence_rule") && !at(rule, "semantic").as_bool() &&
                              contains(strings(rule, "source_roles"), "document") && contains(strings(rule, "target_roles"), role);
                need(traced && role != "intent" && role != "source" && role != "document", "visual projection requires an explicit observation role and trace rule");
            }
            need(starts_with(str(v, "sink_path"), "/"), "graph sink path must be explicit and absolute");
            need(!blank(str(v, "identity_namespace")) && !blank(str(v, "profile_version")), "graph profile/identity namespace must be nonblank");
        }},
        {"ReadingPage", [](const Value& v, const Need& need) { need(num(v, "end") > num(v, "start"), "graph reading pages require nonempty selected text"); }},
        {"PdfReading", [](const Value& v, const Need& need) {
            long long offset = 0, index = 0;
            for (const auto& page : list(v, "pages")) {
                need(num(page, "page_index") == index++ && num(page, "start") == offset, "graph readings require complete ordered source pages");
                offset = num(page, "end") + 2;
            }
        }},
        {"VisualReading", [](const Value& v, const Need& need) {
            const Chars text(str(v, "text"));
            size_t cursor = 0;
            for (const auto& span : list(v, "spans")) {
                const auto start = static_cast<size_t>(num(span, "start")), end = static_cast<size_t>(num(span, "end"));
                need(start == cursor && end == start + py_len(str(span, "quote")) && text.slice(start, end) == str(span, "quote") &&
                         (!cursor || text.slice(cursor - 2, cursor) == "\n\n") && (str(span, "basis") != "reviewed_visual_claim" || has(v, "interpretation_sha256")),
                     "visual spans require exact ordered derived text and review");
                cursor = end + 2;
            }
            need(cursor - 2 == text.size() && has(v, "pdf_page_index") == has(v, "pdf_region"), "visual reading requires complete text and paired PDF crop anchors");
        }},
        {"LocalInput", [](const Value& v, const Need& need) { need(str(v, "source_id") == "urn:ghimera:local:" + str(v, "sha256"), "local source identity must bind the pinned original bytes"); }},
        {"SourceRefresh", [](const Value& v, const Need& need) { need(at(v, "checked_at").as_number() >= at(v, "captured_at").as_number(), "source revalidation cannot precede its original capture"); }},
        {"Node", [](const Value& v, const Need& need) {
            const bool page = str(v, "role") == "document";
            const auto& url = str(v, "source_url");
            const auto& bytes = str(v, "content_sha256");
            const auto& pictures = list(v, "visual_readings");
            need(distinct(field_of(pictures, "image_sha256")) && std::all_of(pictures.begin(), pictures.end(), [&](const Value& r) {
                return str(r, "parent_sha256") == bytes && str(r, "parent_url") == url;
            }), "visual graph readings require their exact parent representation");
            if (const auto& r = at(v, "source_refresh"); !r.is_null())
                need(str(r, "source_url") == url && str(r, "source_sha256") == bytes && !has(v, "local_input") && !has(v, "human_browser"),
                     "refreshed graph documents require their exact reuse representation");
            if (const auto& b = at(v, "human_browser"); !b.is_null())
                need(page && str(b, "final_url") == url && browser::capture_digest(b) == bytes && !has(v, "transport") && !has(v, "local_input"),
                     "browser graph evidence belongs to its captured document");
            if (const auto& f = at(v, "local_input"); !f.is_null())
                need(page && str(f, "source_id") == url && str(f, "sha256") == bytes && !has(v, "transport"), "local graph evidence belongs to its original document version");
            if (page) {
                need(has(v, "text") && has(v, "content_sha256") && has(v, "source_url"), "document graph node needs version, URL and retained text");
                need(str(v, "text_sha256") == sha256_hex(str(v, "text")), "document text digest must match its retained reading");
                if (const auto& pdf = at(v, "pdf_reading"); !pdf.is_null()) {
                    need(str(pdf, "source_sha256") == bytes, "graph PDF reading must bind its original source");
                    need(reading_fits(pdf, str(v, "text")), "graph reading must bind the exact selected text and page spans");
                }
            } else {
                need(!has(v, "text") && !has(v, "text_sha256") && !has(v, "content_sha256"), "content version fields belong only to document nodes");
            }
            if (!pictures.empty() || has(v, "source_refresh") || has(v, "pdf_reading") || has(v, "retained_source"))
                need(page && str(v, "identity") == document_identity(v), "a graph document must bind its exact representation identity");
        }},
        {"Evidence", [](const Value& v, const Need& need) {
            need(num(v, "end") > num(v, "start"), "evidence span must be nonempty");
            const auto& basis = str(v, "basis");
            const auto pages = numbers(v, "page_indices");
            if (basis == "image_ocr" || basis == "reviewed_visual_claim")
                return need(has(v, "visual_anchor") && !has(v, "reading_sha256") && pages.size() <= 1, "visual evidence requires geometry rather than native reading offsets");
            const bool reviewed = basis == "reviewed_pdf_transcription";
            need(reviewed == !pages.empty() && reviewed == has(v, "reading_sha256") && rising(pages) && !has(v, "visual_anchor"),
                 "graph evidence must distinguish native and reviewed page readings");
        }},
        {"HumanDecision", [](const Value& v, const Need& need) {
            const auto members = strings(v, "members"), retracts = strings(v, "retracts");
            const bool undo = str(v, "operation") == "retract";
            need(distinct(members) && distinct(retracts) && distinct(digests(list(v, "evidence"))) &&
                     (undo ? members.empty() && !retracts.empty() && !has(v, "valid_from") && !has(v, "valid_to") : members.size() >= 2) &&
                     !dates_reversed(v) && !blank(str(v, "authority")) && !blank(str(v, "revision")) && !blank(str(v, "reason")),
                 "identity decisions require distinct members, evidence and valid dates");
        }},
        {"ModelDecision", [](const Value& v, const Need& need) {
            checks().at("HumanDecision")(v, need);
            need(call_done(at(v, "proposal_call"), "identity_propose") && call_done(at(v, "review_call"), "identity_review") &&
                     str(v, "authority") == str(at(at(v, "review_call"), "service"), "model_id"),
                 "model-reviewed identity requires its actual separate successful calls");
        }},
        {"Edge", [](const Value& v, const Need& need) {
            need(has(v, "claim_status") == has(v, "model_request_sha256"), "model assertions require their producing request digest");
            need(has(v, "claim_status") || (!has(v, "valid_from") && !has(v, "valid_to")), "extraction dates require an explicit model assertion");
        }},
        {"Batch", [](const Value& v, const Need& need) {
            need(!list(v, "nodes").empty() || !list(v, "edges").empty() || !list(v, "identity_decisions").empty(), "empty graph batch");
            need((num(v, "sequence") == 0) == !has(v, "previous_digest"), "first graph batch alone has no predecessor");
        }},
        {"ImageCandidate", [](const Value& v, const Need& need) {
            const auto& crop = at(v, "pdf_crop");
            need(crop.is_null() || (at(crop, "source_sha256") == at(v, "parent_sha256") && !has(v, "responsive") &&
                                    str(v, "url") == str(v, "parent_url") + "#ghimera-figure=" + std::to_string(num(v, "element_index"))),
                 "PDF figure candidates require exact source and figure locator");
        }},
        {"Image", [](const Value& v, const Need& need) {
            auto raw = str(v, "raw");  // pydantic writes bytes in the alphabet for addresses
            std::replace(raw.begin(), raw.end(), '-', '+');
            std::replace(raw.begin(), raw.end(), '_', '/');
            need(sha256_hex(base64_decode(raw)) == str(v, "sha256") && str(at(v, "ocr"), "image_sha256") == str(v, "sha256"), "visual evidence must retain its exact original image");
            if (const auto& i = at(v, "interpretation"); !i.is_null())
                need(str(i, "image_sha256") == str(v, "sha256") && at(i, "relevant").as_bool(), "only relevant, reviewed interpretations may be retained");
        }},
        {"Usage", [](const Value& v, const Need& need) { need(num(v, "total_tokens") == num(v, "prompt_tokens") + num(v, "completion_tokens"), "token spend must reconcile"); }},
        {"Call", [](const Value& v, const Need& need) {
            need(!has(v, "output_contract_failure") || str(v, "outcome") == "refused", "output-contract failure belongs only to a refused call");
        }},
        {"Definition", [](const Value& v, const Need& need) { need(!blank(str(v, "definition")), "semantic definitions cannot be blank"); }},
        {"Verification", [](const Value& v, const Need& need) {
            const char version = str(v, "schema").back();
            need((version >= '3') == has(v, "max_coverage_findings"), "grounded verification requires an explicit coverage finding limit");
            need((version == '4') == has(v, "max_mentions_per_call") && (version == '4') == has(v, "max_relations_per_call"),
                 "only verification/4 requires both explicit batch item limits");
            need(version == '4' || !has(v, "prompt_profile"), "the selected review profile requires explicit batching");
        }},
        {"Failure", [](const Value& v, const Need& need) { need(distinct(strings(v, "allowed_refusals")), "semantic failure codes must be distinct"); }},
        {"Semantics", [](const Value& v, const Need& need) {
            static const std::map<char, std::string> profiles = {{'1', ""}, {'2', "explicit_mention_keys"}, {'3', "native_span_keys"},
                {'4', "defined_ontology"}, {'5', "graph_bound_native_spans"}, {'6', "reviewed_graph_bound_native_spans"}};
            const char version = str(v, "schema").back();
            need(str(v, "prompt_profile") == profiles.at(version), "semantic schema requires its exact versioned prompt profile");
            const auto roles = strings(v, "entity_roles"), rules = strings(v, "relation_rules");
            need(distinct(roles) && distinct(rules) && !contains(rules, str(v, "mention_rule")), "semantic roles and relation rules must be distinct");
            const auto named = field_of(list(v, "role_definitions"), "name"), related = field_of(list(v, "relation_definitions"), "name");
            const bool reviewed = version == '4' || version == '6';
            if (version >= '4')
                need(subset(named, roles) && subset(roles, named) && subset(related, rules) && subset(rules, related) && distinct(named) && distinct(related) &&
                         (!reviewed || has(v, "verification")),
                     reviewed ? "defined ontology requires complete unique definitions and verification" : "defined ontology requires complete unique definitions");
            else need(named.empty() && related.empty() && !has(v, "verification"), "definitions and verification require semantics/4");
            need(version != '5' || !has(v, "verification"), "graph-bound /5 assertions are unreviewed: omit verification");
            need(reviewed || !has(v, "failure"), "bounded failure continuation requires semantics/4 or /6");
        }},
        {"Mention", [](const Value& v, const Need& need) { need(!blank(str(v, "surface")), "named entity mentions cannot be blank"); }},
        {"Assertion", [](const Value& v, const Need& need) {
            need(!dates_reversed(v), "asserted validity dates cannot run backwards");
            need(distinct(strings(v, "citation_ids")), "relation citations must be distinct");
        }},
        {"SemanticProposal", [](const Value& v, const Need& need) {
            const auto keys = field_of(list(v, "mentions"), "key");
            need(distinct(keys) && subset(field_of(list(v, "relations"), "source"), keys) && subset(field_of(list(v, "relations"), "target"), keys),
                 "relations require unique, observed mention keys");
        }},
        {"Similarity", [](const Value& v, const Need& need) {
            need(num(v, "total_chars") == num(v, "selected_chars") + num(v, "omitted_chars"), "native context coverage must reconcile");
            long long end = 0, covered = 0, last = -1;
            long long last_end = -1;
            double best = -2;
            for (const auto& w : list(v, "windows")) {
                const auto a = num(w, "start"), b = num(w, "end");
                need(b > a && b <= num(v, "total_chars"), "similarity windows must lie inside native text");
                need(std::pair(a, b) > std::pair(last, last_end), "similarity windows must be distinct and in native order");
                covered += std::max(0LL, b - std::max(a, end)), end = std::max(end, b), last = a, last_end = b;
                best = std::max(best, at(w, "cosine").as_number());
            }
            need(covered == num(v, "selected_chars"), "selected coverage must be the union of native windows");
            need(at(v, "document_cosine").as_number() == best, "document similarity is the maximum selected native-window similarity");
        }},
        {"ScoringReading", [](const Value& v, const Need& need) { need(sha256_hex(str(v, "native_text")) == str(v, "text_sha256"), "retained native reading must bind its exact original text digest"); }},
        {"ScoredWindow", [](const Value& v, const Need& need) {
            const auto start = num(v, "start");
            const Chars text(str(v, "text"));
            need(num(v, "end") > start && static_cast<long long>(text.size()) == num(v, "end") - start && sha256_hex(str(v, "text")) == str(v, "text_sha256"),
                 "selected window must bind its exact unchanged native text");
            std::pair<long long, long long> last{-1, -1};
            for (const auto& seed : list(v, "anchors")) {
                const std::pair at_{num(seed, "start"), num(seed, "end")};
                need(at_.first >= start && at_.second <= num(v, "end") && at_ > last &&
                         sha256_hex(text.slice(static_cast<size_t>(at_.first - start), static_cast<size_t>(at_.second - start))) == str(seed, "text_sha256"),
                     "selected anchors must bind exact original scored native spans in order");
                last = at_;
            }
        }},
        {"ScoredContext", [](const Value& v, const Need& need) {
            long long last = -1, selected = 0;
            for (const auto& w : list(v, "windows")) {
                need(num(w, "start") > last && num(w, "end") <= num(v, "total_chars"), "selected windows must be ordered, distinct and disjoint");
                last = num(w, "end"), selected += last - num(w, "start");
            }
            need(selected == num(v, "selected_chars") && num(v, "total_chars") == selected + num(v, "omitted_chars") && distinct(strings(v, "omissions")),
                 "selected and omitted native characters must reconcile exactly");
        }},
        {"SemanticRefusal", [](const Value& v, const Need& need) {
            const auto& phase = str(v, "phase");
            need(num(v, "end") > num(v, "start") && rising(numbers(v, "review_sequences")), "semantic refusal requires a native window and ordered review records");
            need(phase == "extract" || has(v, "proposal"), "review/projection refusal requires its unchanged validated proposal");
            need(phase != "extract" || (!has(v, "proposal") && list(v, "review_sequences").empty()), "extraction refusal cannot claim a validated proposal or review");
            need(phase != "projection" || !at(v, "continued").as_bool(), "projection failures cannot be continued as model gaps");
        }},
        {"SemanticReview", [](const Value& v, const Need& need) {
            need(distinct(field_of(list(v, "mentions"), "key")) && distinct(field_of(list(v, "relations"), "index")), "each proposed item requires one distinct assessment");
        }},
        {"Check", [](const Value& v, const Need& need) { need(!blank(str(v, "reason")), "semantic check requires a nonblank dimension-specific reason"); }},
        {"CheckedMention", [](const Value& v, const Need& need) {
            const auto& c = at(v, "checks");
            need(str(v, "verdict") == combined({&at(c, "named_entity"), &at(c, "role")}), "mention summary must match every explicit review dimension");
        }},
        {"CheckedRelation", [](const Value& v, const Need& need) {
            const auto& c = at(v, "checks");
            need(str(v, "verdict") == combined({&at(c, "entailment"), &at(c, "direction"), &at(c, "validity")}), "relation summary must match every explicit review dimension");
        }},
        {"GroundedRelation", [](const Value& v, const Need& need) {
            const auto& c = at(v, "checks");
            need(str(v, "verdict") == combined({&at(c, "entailment"), &at(c, "direction"), &at(at(c, "validity"), "assessment")}), "relation summary must match asserted review dimensions");
        }},
        {"FactorizedSemanticReview", [](const Value& v, const Need& need) { checks().at("SemanticReview")(v, need); }},
        {"Witness", [](const Value& v, const Need& need) { need(!blank(str(v, "surface")), "native review witnesses cannot be blank"); }},
        {"OmittedMention", [](const Value& v, const Need& need) { need(!blank(str(v, "surface")), "native review witnesses cannot be blank"); }},
        {"DateCheck", [](const Value& v, const Need& need) {
            need(at(v, "asserted").as_bool() == has(v, "assessment"), "asserted dates require an assessment; unasserted dates have none");
        }},
        {"QuoteTemplate", [](const Value& v, const Need& need) {
            Value packet = Value::array();
            for (const Value& part : {Value("ghimera.native-quote/1"), at(v, "citation_id"), at(v, "start"), at(v, "end"), at(v, "quote")}) packet.push(part);
            need(num(v, "end") - num(v, "start") == static_cast<long long>(py_len(str(v, "quote"))) && !blank(str(v, "quote")) &&
                     str(v, "quote_id") == sha256_hex(json::dump(packet)),
                 "native quote template must bind its exact source slice");
        }},
        {"GroundedSemanticReview", [](const Value& v, const Need& need) {
            checks().at("SemanticReview")(v, need);
            const auto& findings = list(v, "coverage_findings");
            need((str(v, "coverage") == "incomplete") == !findings.empty(), "incomplete coverage requires concrete native omission witnesses");
            need(distinct(digests(findings)), "coverage witnesses must be distinct");
            const auto &dimensions = at(v, "dimension_response"), &quotes = at(v, "quote_response");
            need(dimensions.is_null() || quotes.is_null(), "only one actual model-facing review payload may be retained");
            const Value& seen = quotes.is_null() ? dimensions : at(quotes, "response");
            if (seen.is_null()) return;
            const auto same = [&](const char* items, const char* key) {
                const auto &a = list(seen, items), &b = list(v, items);
                return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](const Value& x, const Value& y) {
                    return at(x, key) == at(y, key) && at(x, "reason") == at(y, "reason") && at(x, "checks") == at(y, "checks");
                });
            };
            bool found = quotes.is_null() ? list(seen, "coverage_findings") == findings : list(seen, "coverage_findings").size() == findings.size();
            for (size_t i = 0; found && !quotes.is_null() && i < findings.size(); ++i) {
                const Value& chosen = list(seen, "coverage_findings")[i];
                if (str(chosen, "kind") == "mention") { found = chosen == findings[i]; continue; }
                const Value* quote = nullptr;
                for (const auto& t : list(quotes, "templates"))
                    if (str(t, "quote_id") == str(at(chosen, "evidence"), "quote_id")) quote = &t;
                found = quote && findings[i] == with(chosen, "evidence", object({{"surface", at(*quote, "quote")}, {"citation_id", at(*quote, "citation_id")}, {"occurrence", at(*quote, "occurrence")}}));
            }
            need(found && !has(seen, "model_call") && at(seen, "proposal_digest") == at(v, "proposal_digest") && at(seen, "coverage") == at(v, "coverage") &&
                     at(seen, "coverage_reason") == at(v, "coverage_reason") && same("mentions", "key") && same("relations", "index"),
                 "derived review must preserve every independent model judgment");
        }},
        {"ReviewSelection", [](const Value& v, const Need& need) {
            need(distinct(strings(v, "mention_keys")) && distinct(numbers(v, "relation_indices")), "review selection items must be distinct");
            need(at(v, "coverage").as_bool() == (list(v, "mention_keys").empty() && list(v, "relation_indices").empty()),
                 "whole-window coverage is a separate call from selected assessments");
        }},
        {"ReviewPart", [](const Value& v, const Need& need) {
            const auto &selected = at(v, "selection"), &review = at(v, "review");
            const auto keys = field_of(list(review, "mentions"), "key"), chosen = strings(selected, "mention_keys");
            std::vector<long long> indices;
            for (const auto& r : list(review, "relations")) indices.push_back(num(r, "index"));
            auto wanted = numbers(selected, "relation_indices");
            std::sort(indices.begin(), indices.end()), std::sort(wanted.begin(), wanted.end());
            need(subset(keys, chosen) && subset(chosen, keys) && indices == wanted &&
                     (at(selected, "coverage").as_bool() || (str(review, "coverage") == "uncertain" && list(review, "coverage_findings").empty())) &&
                     call_done(at(review, "model_call"), "semantic_review"),
                 "review part requires exactly its selected successful assessments");
        }},
        {"BatchedSemanticReview", [](const Value& v, const Need& need) {
            checks().at("SemanticReview")(v, need);
            const auto& parts = list(v, "parts");
            const Value& last = at(parts.back(), "review");
            Array mentions, relations;
            bool right = at(at(parts.back(), "selection"), "coverage").as_bool();
            for (size_t i = 0; i < parts.size(); ++i) {
                const auto& review = at(parts[i], "review");
                right = right && (i + 1 == parts.size() || !at(at(parts[i], "selection"), "coverage").as_bool()) && at(review, "proposal_digest") == at(v, "proposal_digest");
                for (const auto& m : list(review, "mentions")) mentions.push_back(m);
                for (const auto& r : list(review, "relations")) relations.push_back(r);
            }
            need(right && mentions == list(v, "mentions") && relations == list(v, "relations") && at(v, "coverage") == at(last, "coverage") &&
                     at(v, "coverage_reason") == at(last, "coverage_reason") && at(v, "coverage_findings") == at(last, "coverage_findings") && at(v, "model_call") == at(last, "model_call"),
                 "assembled review must preserve its exact parts and final coverage call");
        }},
        {"SemanticWindow", [](const Value& v, const Need& need) {
            const auto &proposal = at(v, "proposal"), &call = at(proposal, "model_call"), &review = at(v, "review");
            need(num(v, "end") > num(v, "start") && call_done(call, "semantic_extract"), "semantic windows require a successful bounded source call");
            need((str(v, "schema") == "ghimera.semantic-window/2") == !review.is_null(), "reviewed windows require semantic-window/2 and actual review evidence");
            const auto entities = field_of(list(v, "entities"), "key"), out = field_of(list(v, "excluded_mentions"), "key"), lost = field_of(list(v, "excluded_relations"), "index");
            if (review.is_null()) need(out.empty() && lost.empty(), "legacy windows cannot silently quarantine proposed items");
            else {
                const auto keys = field_of(list(proposal, "mentions"), "key");
                auto kept = entities, all = keys, judged = field_of(list(review, "mentions"), "key");
                kept.insert(kept.end(), out.begin(), out.end());
                std::sort(kept.begin(), kept.end()), std::sort(all.begin(), all.end()), std::sort(judged.begin(), judged.end());
                std::vector<std::string> indices;
                for (size_t i = 0; i < list(proposal, "relations").size(); ++i) indices.push_back(std::to_string(i));
                const auto weighed = field_of(list(review, "relations"), "index");
                need(call_done(at(review, "model_call"), "semantic_review") && str(review, "proposal_digest") == digest(proposal) && judged == all && kept == all &&
                         subset(weighed, indices) && weighed.size() == indices.size() && distinct(lost) && subset(lost, indices),
                     "independent review must bind the complete original proposal");
            }
            for (const auto& entity : list(v, "entities")) {
                const auto& e = at(entity, "evidence");
                need(at(e, "document_id") == at(v, "graph_document_id") && at(e, "document_sha256") == at(v, "document_sha256") && at(e, "text_sha256") == at(v, "text_sha256") &&
                         num(v, "start") <= num(e, "start") && num(e, "end") <= num(v, "end") && at(at(entity, "node"), "label") == at(e, "quote"),
                     "semantic mentions require native evidence in this window");
            }
            for (const char* field : {"edges", "held_edges"})
                for (const auto& edge : list(v, field))
                    need(has(edge, "claim_status") && at(edge, "model_request_sha256") == at(call, "request_sha256"), "extracted edges are versioned model assertions, never corroborated facts");
        }},
        {"IdentityPlanning", [](const Value& v, const Need& need) {
            auto rules = strings(v, "alias_rules");
            for (const auto& r : strings(v, "exclusive_relations")) rules.push_back(r);
            need(distinct(rules), "identity rules must be distinct and cannot also be exclusive");
        }},
        {"IdentityGroup", [](const Value& v, const Need& need) {
            const auto bases = strings(v, "bases"), aliases = strings(v, "alias_relation_ids");
            need(list(v, "node_ids").size() >= 2 && distinct(strings(v, "node_ids")) && distinct(bases) && distinct(aliases) && !aliases.empty() == contains(bases, "model_asserted_alias"),
                 "identity candidate must retain distinct members and alias basis");
        }},
        {"Dispute", [](const Value& v, const Need& need) { need(str(v, "left_relation_id") != str(v, "right_relation_id"), "competing assertions require two distinct original claims"); }},
        {"IdentityView", [](const Value& v, const Need& need) {
            need(distinct(field_of(list(v, "groups"), "id")) && distinct(field_of(list(v, "disputes"), "id")), "identity/dispute references must be distinct");
            std::vector<std::string> members;
            for (const auto& g : list(v, "groups"))
                for (const auto& m : strings(g, "node_ids")) members.push_back(m);
            need(distinct(members), "one observed mention cannot appear in multiple candidate groups");
        }},
        {"GraphPlanning", [](const Value& v, const Need& need) {
            const char version = str(v, "schema").back();
            need((version != '1') == (num(v, "max_gaps") > 0), "graph-planning/2 through /5 require an explicit positive gap limit");
            need(version >= '4' || (version == '3') == has(v, "identity"), "graph-planning/3 requires its explicit identity policy");
            need(str(v, "selection") != "identity_first" || has(v, "identity"), "identity-first selection requires an explicit identity policy");
            need(version == '5' || !has(v, "resolved_as_of"), "dated resolved planning requires graph-planning/5");
            const auto rules = strings(v, "relation_rules");
            const auto& identity = at(v, "identity");
            need(subset(strings(identity, "alias_rules"), rules) && subset(strings(identity, "exclusive_relations"), rules), "identity rules must belong to the selected planning ontology");
            need(distinct(strings(v, "entity_roles")) && distinct(rules), "graph planning roles and relations must be unique");
        }},
        {"CoverageGap", [](const Value& v, const Need& need) { need(num(v, "end") > num(v, "start"), "planning gap requires a nonempty native window"); }},
        {"RefusalGap", [](const Value& v, const Need& need) {
            const auto& phase = str(v, "phase");
            need(num(v, "end") > num(v, "start") && rising(numbers(v, "review_sequences")), "planning refusal requires its native window");
            need((phase == "extract") == !has(v, "proposal_digest") && (phase != "extract" || list(v, "review_sequences").empty()), "planning refusal cannot fabricate its proposal/review stage");
            need(phase != "projection" || !at(v, "continued").as_bool(), "planning refusal cannot continue a failed projection");
        }},
        {"SelectionGap", [](const Value& v, const Need& need) {
            const auto &selection = at(v, "selection"), &context = at(selection, "context"), &source = at(v, "source");
            need(at(source, "document_id") == at(selection, "graph_document_id") && at(source, "source_url") == at(context, "source_url") &&
                     at(source, "document_sha256") == at(context, "source_sha256") && at(source, "text_sha256") == at(context, "text_sha256") && num(v, "start") == 0 &&
                     num(v, "end") == num(context, "total_chars") && num(v, "omitted_chars") == num(context, "omitted_chars") && str(v, "id") == "gap:" + digest(selection),
                 "selection gap must bind exact unique unselected original coverage");
        }},
        {"PlanningGraph", [](const Value& v, const Need& need) {
            const char version = str(v, "schema").back();
            const auto &gaps = list(v, "gaps"), &history = list(v, "resolution_history"), &relations = list(v, "relations");
            const auto& identity = at(v, "identity");
            need(version != '1' || (gaps.empty() && !num(v, "omitted_gaps")), "planning gaps require planning-graph/2");
            need(version >= '4' || (version == '3') == !identity.is_null(), "planning-graph/3 requires its retained identity/dispute view");
            need(version >= '4' || std::none_of(gaps.begin(), gaps.end(), [](const Value& g) { return str(g, "kind") == "semantic_refusal"; }), "failed-window gaps require planning-graph/4");
            need((version == '5') == has(v, "resolved"), "resolved planning requires its versioned view");
            need(version == '5' || (history.empty() && !num(v, "omitted_resolution_decisions")), "resolution history belongs only to planning-graph/5");
            std::vector<std::string> nodes;
            std::vector<const Value*> evidence;
            for (const auto& e : list(v, "entities")) nodes.push_back(str(at(e, "node"), "id")), evidence.push_back(&at(e, "evidence"));
            const auto edges = field_of(relations, "id"), documents = field_of(list(v, "sources"), "document_id");
            need(distinct(nodes) && distinct(documents) && distinct(edges) && distinct(field_of(gaps, "id")), "planning graph identities must be unique");
            std::map<std::string, const Value*> sources;
            for (const auto& s : list(v, "sources")) sources[str(s, "document_id")] = &s;
            std::set<std::string> used;
            for (const auto& gap : gaps) {
                const auto found = sources.find(str(at(gap, "source"), "document_id"));
                need(found != sources.end() && *found->second == at(gap, "source"), "planning gap requires its retained source identity");
                used.insert(found->first);
            }
            for (const auto& edge : relations) {
                need(has(edge, "claim_status") && contains(nodes, str(edge, "source")) && contains(nodes, str(edge, "target")), "planning relations require asserted, selected endpoints");
                for (const auto& e : list(edge, "evidence")) evidence.push_back(&e);
            }
            for (const auto& decision : history)
                for (const auto& e : list(decision, "evidence")) evidence.push_back(&e);
            for (const Value* e : evidence) {
                const auto found = sources.find(str(*e, "document_id"));
                need(found != sources.end() && at(*found->second, "document_sha256") == at(*e, "document_sha256") && at(*found->second, "text_sha256") == at(*e, "text_sha256"),
                     "planning evidence requires its retained source identity");
                used.insert(found->first);
            }
            need(used.size() == sources.size(), "planning graph cannot add unreferenced source identities");
            const auto groups = field_of(list(identity, "groups"), "id");
            for (const auto& g : list(identity, "groups"))
                need(subset(strings(g, "node_ids"), nodes) && subset(strings(g, "alias_relation_ids"), edges), "identity questions require their selected original observations");
            for (const auto& d : list(identity, "disputes"))
                need(contains(edges, str(d, "left_relation_id")) && contains(edges, str(d, "right_relation_id")) &&
                         (contains(nodes, str(d, "subject_reference")) || contains(groups, str(d, "subject_reference"))),
                     "identity questions require their selected original observations");
        }},
        {"IdentityAutomation", [](const Value& v, const Need& need) { need(distinct(strings(v, "roles")), "identity automation roles must be distinct"); }},
        {"IdentityPair", [](const Value& v, const Need& need) {
            const auto m = strings(v, "members");
            need(m.size() == 2 && m[0] < m[1], "identity pair requires two ordered original members");
        }},
        {"Hypothesis", [](const Value& v, const Need& need) { need(!dates_reversed(v), "identity hypothesis dates are reversed"); }},
        {"Row", [](const Value& v, const Need& need) {
            const auto& event = str(v, "event");
            const auto belongs = [&](const char* field, const char* to) { need(has(v, field) == (event == to), "a log row carries the evidence of its own event"); };
            belongs("model_intent", "model_intent"), belongs("model_ack", "model_ack"), belongs("semantic_selection", "semantic_selection");
            belongs("scoring_reading", "scoring_source"), belongs("similarity", "scoring"), belongs("identity_observation", "identity_resolution"), belongs("identity_history", "identity_history");
            need(!has(v, "model_ack") || num(at(v, "model_ack"), "intent_sequence") < num(v, "sequence"), "model acknowledgement must refer to an earlier intent");
            const auto &window = at(v, "semantic_window"), &failed = at(v, "semantic_refusal"), &review = at(v, "semantic_review"), &call = at(v, "model_call");
            need(window.is_null() || event == "semantic", "semantic projections belong to their call observation");
            if (event == "semantic") need(window.is_null() == has(v, "refusal"), "semantic calls require a source-bound projection or refusal");
            need(window.is_null() || (at(v, "url") == at(window, "source_url") && call == at(at(window, "proposal"), "model_call")), "semantic ledger metadata must match its window and call");
            need(failed.is_null() || (event == "semantic" && has(v, "refusal") && window.is_null() && at(v, "url") == at(failed, "source_url") &&
                                      (!has(failed, "proposal") || call == at(at(failed, "proposal"), "model_call"))),
                 "semantic refusal must bind its failed window and original extractor");
            need(review.is_null() || event == "semantic_review", "semantic review belongs to its review call observation");
            if (event == "semantic_review") need(review.is_null() == has(v, "refusal"), "semantic review requires its assessment or refusal");
            need(review.is_null() || (call == at(review, "model_call") && call_done(call, "semantic_review")), "semantic review must bind its actual model call");
            need(!has(v, "planning_graph") || event == "plan", "planning graph belongs to its observed planning call");
            if (event == "identity_propose" || event == "identity_review") {
                const auto& result = at(v, event == "identity_propose" ? "identity_proposal" : "identity_review");
                need(has(v, "identity_request") && result.is_null() == has(v, "refusal"), "identity call requires its exact request and observed result or refusal");
                need(result.is_null() || call == at(result, "model_call"), "identity call evidence must be the original observed call");
            } else need(!has(v, "identity_request") && !has(v, "identity_proposal") && !has(v, "identity_review"), "identity model results belong to their native call observations");
        }}};
    return all;
}

void check(const std::string& type, const Value& v, const std::string& where) {
    const auto found = checks().find(type);
    if (found == checks().end()) return;
    found->second(v, [&](bool holds, const char* rule) {
        if (!holds) strict::refuse(where, rule);
    });
}

}  // namespace
}  // namespace ghn::graph
