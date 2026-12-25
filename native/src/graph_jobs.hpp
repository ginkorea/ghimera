// The AI jobs that fill the graph: names, bodies, places and stated relations taken from a page's own words,
// a second AI's check of them, and whether two names are one (port of ghimera.semantic_graph and its parts,
// identity_automation and graph_planning). Every step leaves a row in the run's log, as the Python core writes
// it, and is checked against the rows before it. The servers stay outside, behind AiModel and Encoder.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ai_role.hpp"
#include "graph.hpp"
#include "model_log.hpp"

namespace ghn::graph {

// The parts of a recipe that the graph's jobs read, held to each other. Sections they don't read are ignored.
struct Recipe {
    Value graph, semantics, identity_automation, planning, model_work, scoring;
    std::optional<ai::ModelBindings> models;
    long long max_model_input_chars = 0;  // [research]; 0 without one
    bool retained_evidence = false;

    explicit Recipe(const Value& raw);
    const ai::ModelService& model(const std::string& role) const;
    const Value& service(const std::string& role) const { return model(role).record; }
};

// A run's log as the graph's jobs read it: whole records, in order. Two jobs at a time need one each.
class RunLog {
public:
    explicit RunLog(const Array& rows = {});                          // a log of its own, in memory
    explicit RunLog(ai::StepLog& log, ModelLog* models = nullptr);  // the run's; `models` writes its model calls down
    const Array& rows() const;                                      // with all that others added by now
    const Value& add(const std::string& event, Value fields);
    ModelLog& models(const Recipe& recipe);

private:
    std::shared_ptr<ai::StepLog> own_;
    std::shared_ptr<ModelLog> own_models_;
    ai::StepLog* log_;
    ModelLog* models_ = nullptr;
    mutable Array rows_;
};

// A model call that did not give a usable reply; its evidence is null when nothing is known of it.
using CallRefused = AiCallError;

// One request to a model and what its reply has to be.
struct ModelJob {
    ai::PromptInput prompt;
    std::string reply;  // the reply's record
    Value schema;       // its shape, narrowed to this request
};
Value ask(AiModel& model, const ai::ModelService& service, const ModelJob& job);  // the settled reply with its model_call
void check_size(const Recipe& recipe, const ai::ModelService& service, const ModelJob& job);  // before anything is sent
Value model_identity(const Value& service);
// Runs a call with its reservation logged before it and its outcome after it, where the recipe has [model_work].
Value logged_call(const Recipe& recipe, RunLog& log, const std::string& phase, const Value& service, const Value& url, const Array& records, const Value& values,
                  const std::function<Value()>& call);

// ── names and relations from pages ──────────────────────────────────────────
Value graph_contract(const Recipe& recipe);  // null for the older recipe versions
Value window_citation(const GraphDocument& document, size_t start, size_t end);
std::string citation_id(const Value& citation);
ModelJob extraction_job(const Recipe& recipe, const std::string& question, const GraphDocument& document, size_t start, size_t end);
ModelJob review_job(const Recipe& recipe, const std::string& question, const GraphDocument& document, size_t start, size_t end,
                    const Value& proposal, const Value& selection = {});
// The review in its final form, from the shape the model was asked to answer in.
Value finish_review(const Recipe& recipe, const GraphDocument& document, size_t start, size_t end, const Value& selection, const Value& reply);
Array review_selections(const Value& verification, const Value& proposal);
Value assemble_review(const Value& proposal, const Array& parts);
Array quote_templates(const std::string& quote, const std::string& citation);
void check_findings(const Value& semantics, const Array& findings, const std::string& quote, const std::string& citation, const Value& proposal = {});

void check_proposal(const Recipe& recipe, const Value& proposal, const GraphDocument& document, size_t start, size_t end);
// With a selection, the review is one part: exactly those names and relations.
void check_review(const Recipe& recipe, const Value& proposal, const Value& review, const GraphDocument& document, size_t start, size_t end,
                  const Value& selection = {});

// What a checked proposal puts in the graph: each name at its exact place, or why it is left out.
Value project(const Recipe& recipe, const ResearchGraph& graph, const std::string& document_id, const GraphDocument& document, const Value& proposal,
              size_t start, size_t end, long long omitted, const Value& review = {}, const Value& selection = {}, const Value& selection_ref = {});

// ── only the passages closest to the question ───────────────────────────────
struct Passages {
    long long window_chars = 0, overlap_chars = 0, max_windows = 0;
};
// Scores a page's passages against the question and logs the scores, where the run has no scoring of its own.
void score_passages(RunLog& log, Encoder& encoder, const Passages& passages, const GraphDocument& document, const std::string& question);
Value select_passages(const Recipe& recipe, const GraphDocument& document, const std::string& document_id, const std::string& question, const Array& rows);
void check_selection(const Value& selection, const GraphDocument& document, const Value& semantics);
std::map<std::string, Value> check_selection_rows(const Recipe& recipe, const Array& rows);  // the plans, by document

class SemanticStage {
public:
    SemanticStage(const Recipe& recipe, AiModel& extractor, AiModel* reviewer = nullptr);
    void extract(const std::string& question, const GraphDocument& document, const std::string& document_id, ResearchGraph& graph, RunLog& log,
                 bool record_every_refusal = false);

private:
    Value review(const std::string& question, const GraphDocument& document, size_t start, size_t end, const Value& proposal, RunLog& log, const Value& plan, const Value& ref, Array& rows);
    Value review_once(const std::string& question, const GraphDocument& document, size_t start, size_t end, const Value& proposal, RunLog& log, const Value& selection,
                      const Value& plan, const Value& ref, Array& rows);
    const Recipe& recipe_;
    AiModel& extractor_;
    AiModel* reviewer_;
};
void check_semantic_rows(const Recipe& recipe, const Array& rows);

// ── two names, one or not ───────────────────────────────────────────────────
class IdentityStage {
public:
    IdentityStage(const Recipe& recipe, AiModel& proposer, AiModel& reviewer);
    // One pass: asks about the pairs not looked at yet, has the answer checked, and records what was supported.
    void run(const std::string& question, ResearchGraph& graph, RunLog& log);

private:
    Value call(RunLog& log, const Value& request, const std::string& phase, AiModel& model, const Value& payload, const std::function<void(const Value&)>& check);
    const Recipe& recipe_;
    AiModel &proposer_, &reviewer_;
};
Value identity_request(const Recipe& recipe, const std::string& question, const Array& rows, const ResearchGraph& graph);
ModelJob identity_job(const Recipe& recipe, const Value& payload);  // an IdentityRequest or an IdentityReviewRequest
Array identity_decisions(const Recipe& recipe, const Value& request, const Value& proposal, const Value& review);
Array acknowledged_history(const Array& rows);
void check_identity_rows(const Recipe& recipe, const Array& rows, const ResearchGraph* graph = nullptr);
// Proves an AI's decisions from the log of the calls that made them.
ResearchGraph::Proof identity_proof(const Recipe& recipe, const RunLog& log);

// ── what the next plan sees ─────────────────────────────────────────────────
Value planning_view(const Recipe& recipe, const Array& rows);  // null without research.graph_context
void check_planning_view(const Recipe& recipe, const Value& view, const std::vector<GraphDocument>& documents);
void check_planning_rows(const Recipe& recipe, const Array& rows);
std::vector<std::string> references(const Value& view);  // what a search may say it follows up on

}  // namespace ghn::graph
