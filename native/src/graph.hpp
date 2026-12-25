// The research graph: the question, its searches, the sources and the pages, with the owner's own roles and
// relations. It only grows, one checked batch at a time, and a batch counts once its file is on disk
// (port of ghimera.graph, identity_resolution, identity_planning, identity_selection and visual_evidence).
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "graph_records.hpp"

namespace ghn::graph {

class GraphSink {
public:
    virtual ~GraphSink() = default;
    virtual Value append(const Value& batch) = 0;  // the checkpoint, once the batch is kept for good
    virtual std::vector<Value> replay() = 0;
};

class MemoryGraphSink : public GraphSink {
public:
    Value append(const Value& batch) override;
    std::vector<Value> replay() override { return batches_; }

private:
    std::vector<Value> batches_;
};

// SINK_PATH/RUN_ID/000000000000.json and so on: one file for each batch, never written twice.
class DirectoryGraphSink : public GraphSink {
public:
    DirectoryGraphSink(Value config, std::string run_id);
    Value append(const Value& batch) override;
    std::vector<Value> replay() override;

private:
    void refuse_links() const;
    Value config_;
    std::string run_id_, path_;
};

// Records by id, in the order they came.
class ById {
public:
    explicit ById(const Array& items = {}) { for (const auto& item : items) put(item); }
    const Value* find(const std::string& id) const {
        const auto found = at_.find(id);
        return found == at_.end() ? nullptr : &items_[found->second];
    }
    void put(const Value& item) {
        if (at_.emplace(str(item, "id"), items_.size()).second) items_.push_back(item);
    }
    const Array& items() const { return items_; }

private:
    Array items_;
    std::unordered_map<std::string, size_t> at_;
};

// A page as the graph and its AI jobs see it.
struct GraphDocument {
    std::string url, sha256, text, title, language;
    Value pdf_reading = {};               // how a scanned PDF's text was read: a PdfReading, or null
    Array images = {};                    // Image records, whose words and findings the graph can show
    Value provenance = Value::object();   // transport, local_input, human_browser, retained_source, source_refresh
    Value record = {};                    // the whole kept document where the caller has one; only digests use it
};

struct EdgeFacts {
    Value evidence = Value::array(), confidence = {}, claim_status = {}, model_request_sha256 = {}, valid_from = {}, valid_to = {};
};

class ResearchGraph {
public:
    // Says no (a SpecError) to decisions of AI models that its own log does not prove.
    using Proof = std::function<void(const Array& decisions, const Value& checkpoint, const Array& history)>;

    ResearchGraph(const Value& config, std::string run_id, GraphSink& sink, Proof proof = {});

    // Reads what is kept, checks all of it, and adds the question. With `expected`, only checks: the kept
    // graph has to be exactly that snapshot.
    void start(const std::string& question, const Value* expected = nullptr);
    void read();  // what is kept, checked, with nothing added

    Value snapshot() const;
    const Value& config() const { return config_; }
    const std::string& config_digest() const { return config_digest_; }
    const std::string& run_id() const { return run_id_; }
    const Value& checkpoint() const { return checkpoint_; }
    const Array& nodes() const { return nodes_.items(); }
    const Array& edges() const { return edges_.items(); }
    const Array& decisions() const { return decisions_.items(); }
    const Value* find(const std::string& node_id) const { return nodes_.find(node_id); }
    const std::string& question_id() const;

    Value node(const std::string& role, const std::string& identity, const std::string& label, const std::string& revision) const;
    Value edge(const std::string& rule, const std::string& source, const std::string& target, const std::string& revision,
               const EdgeFacts& facts = {}) const;
    void append(const Array& nodes, const Array& edges = {}, const Array& decisions = {});

    std::string discovered(const std::string& url, const std::string& parent_id);
    Value document_node(const GraphDocument& document, const std::string& revision) const;
    std::string document(const GraphDocument& document, const std::string& revision);
    // The plan's questions and searches; the node of each search, by the search's digest.
    std::map<std::string, std::string> plan(const Value& plan, const std::string& planner_revision);
    // Each picture's words and findings as nodes of their own, tied to the place in the picture.
    void show_pictures(const std::string& document_id);
    // A person's decision that names are one, or are not, or a decision taken back.
    Value decide(const Value& decision);

private:
    std::string identify(const std::string& role, const std::string& identity) const;
    const Value& rule(const std::string& name) const;
    void validate(const Value& batch) const;
    void apply(const Value& batch);

    Value config_;
    std::string config_digest_, run_id_, question_id_;
    GraphSink& sink_;
    Proof proof_;
    ById nodes_, edges_, decisions_;
    Value checkpoint_;
    bool started_ = false;
    std::mutex writing_;
};

// ── who is who ──────────────────────────────────────────────────────────────
Array active_decisions(const Array& decisions);
// Which names are one, by the decisions that hold on a date; without a date, by those that hold always.
Value resolve_identities(const Array& nodes, const Array& decisions, const Value& as_of = {});
void validate_decisions(const Value& policy, const ById& nodes, const ById& edges, const Array& before, const Array& added);
// Names that may be the same, and claims that may conflict, as questions. Nothing is merged.
Value identity_questions(const Value& policy, const Array& nodes, const Array& edges);

struct Unit {
    std::vector<std::string> nodes, edges;
    bool operator==(const Unit&) const = default;
};
// Keeps a question together: every name in it, and every claim that raised it.
class IdentitySelection {
public:
    IdentitySelection(const Value& policy, const Array& nodes, const Array& edges, const Array& decisions);
    Unit close(const Unit& unit) const;
    std::vector<Unit> questions() const;

private:
    Value view_;
    ById edges_;
    std::map<std::string, size_t> ranks_;
    std::map<std::string, const Value*> groups_;
    std::vector<std::string> resolved_;
};

// ── pictures ────────────────────────────────────────────────────────────────
Value image_reading(const Value& image);  // null when nothing was read or found in it
Array image_readings(const Array& images);
Value pdf_reading(const Value& transcription);  // the reading of a scanned PDF as the graph refers to it, from its whole record

}  // namespace ghn::graph
