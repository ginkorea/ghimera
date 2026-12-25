#include "graph.hpp"

#include "record_shapes.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>

#include "spec.hpp"
#include "util.hpp"

namespace ghn::graph {
namespace fs = std::filesystem;
namespace {

[[noreturn]] void contract(const std::string& why) { throw Refused("graph_contract", why); }
[[noreturn]] void sink_failed(const std::string& why) { throw Refused("graph_sink_failed", why); }

Value checkpoint_of(const Value& batch) {
    return object({{"sequence", at(batch, "sequence")}, {"digest", digest(batch)}});
}

struct Descriptor {
    int fd;
    ~Descriptor() { if (fd >= 0) close(fd); }
};
void write_durably(int fd, const std::string& data) {
    for (size_t done = 0; done < data.size();) {
        const auto n = ::write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) sink_failed("a graph file could not be written");
        done += static_cast<size_t>(n);
    }
    if (fsync(fd)) sink_failed("a graph file could not be written");
}

}  // namespace

// ── where batches are kept ──────────────────────────────────────────────────
Value MemoryGraphSink::append(const Value& batch) {
    const auto sequence = static_cast<size_t>(num(batch, "sequence"));
    if (sequence > batches_.size() || (sequence < batches_.size() && !(batches_[sequence] == batch))) sink_failed("the batch does not follow what is kept");
    if (sequence == batches_.size()) batches_.push_back(batch);
    return checkpoint_of(batch);
}

DirectoryGraphSink::DirectoryGraphSink(Value config, std::string run_id)
    : config_(record("Graph", config, "graph")), run_id_(std::move(run_id)), path_(str(config_, "sink_path") + "/" + run_id_) {
    record("RunName", object({{"run_id", run_id_}}));
}

void DirectoryGraphSink::refuse_links() const {
    for (fs::path p = path_; p != p.root_path(); p = p.parent_path())
        if (fs::is_symlink(p)) sink_failed("the graph's folder or one above it is a link");
}

Value DirectoryGraphSink::append(const Value& batch) {
    const std::string data = canonical(batch);
    if (str(batch, "run_id") != run_id_ || str(batch, "config_digest") != digest(config_)) sink_failed("the batch is of another run or recipe");
    if (static_cast<long long>(data.size()) > num(config_, "max_batch_bytes")) sink_failed("the batch is larger than graph.max_batch_bytes");
    refuse_links();
    make_dirs(path_);
    char name[32];
    std::snprintf(name, sizeof name, "/%012lld.json", num(batch, "sequence"));
    const std::string target = path_ + name;
    const auto same = [&] { return !fs::is_symlink(target) && read_file(target) == data; };
    if (fs::is_symlink(target) || fs::exists(target)) {
        if (!same()) sink_failed("a kept batch differs from this one");
    } else {
        std::string staging = path_ + "/.pending-XXXXXX";
        Descriptor file{mkstemp(staging.data())};
        if (file.fd < 0) sink_failed("the graph's folder cannot be written");
        struct Remove { const std::string& path; ~Remove() { unlink(path.c_str()); } } remove{staging};
        write_durably(file.fd, data);
        if (link(staging.c_str(), target.c_str()) && (errno != EEXIST || !same())) sink_failed("a kept batch differs from this one");
    }
    const Descriptor folder{open(path_.c_str(), O_RDONLY | O_DIRECTORY)};
    if (folder.fd < 0 || fsync(folder.fd)) sink_failed("the graph's folder could not be flushed");
    return checkpoint_of(batch);
}

std::vector<Value> DirectoryGraphSink::replay() {
    refuse_links();
    std::vector<Value> batches;
    if (!fs::exists(path_)) return batches;
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(path_))
        if (entry.path().extension() == ".json") files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    if (static_cast<long long>(files.size()) > num(config_, "max_nodes") + num(config_, "max_edges") + num(at(config_, "identity_resolution"), "max_decisions"))
        sink_failed("more graph files than the recipe allows");
    for (const auto& file : files) {
        char name[32];
        std::snprintf(name, sizeof name, "%012zu.json", batches.size());
        if (file.filename() != name || fs::is_symlink(file) || static_cast<long long>(fs::file_size(file)) > num(config_, "max_batch_bytes"))
            sink_failed("graph file " + file.filename().string() + " is out of order, a link or too large");
        try {
            batches.push_back(record("Batch", json::parse(read_file(file.string())), file.filename().string()));
        } catch (const std::exception& e) {
            sink_failed(e.what());
        }
    }
    return batches;
}

// ── the graph ───────────────────────────────────────────────────────────────
ResearchGraph::ResearchGraph(const Value& config, std::string run_id, GraphSink& sink, Proof proof)
    : config_(record("Graph", config, "graph")), config_digest_(digest(config_)), run_id_(std::move(run_id)), sink_(sink), proof_(std::move(proof)) {
    record("RunName", object({{"run_id", run_id_}}));
    if (!at(config_, "enabled").as_bool()) contract("graph.enabled is false");
}

const std::string& ResearchGraph::question_id() const {
    if (question_id_.empty()) contract("the graph has not started");
    return question_id_;
}

Value ResearchGraph::snapshot() const {
    return record("Snapshot", object({{"schema", "chimera.research-graph/1"}, {"run_id", run_id_}, {"config_digest", config_digest_}, {"nodes", nodes()},
                                      {"edges", edges()}, {"checkpoint", checkpoint_}, {"identity_decisions", decisions()}}));
}

std::string ResearchGraph::identify(const std::string& role, const std::string& identity) const {
    std::string encoded;
    for (const auto& part : {str(config_, "identity_namespace"), role, identity}) encoded += std::to_string(part.size()) + ":" + part;
    return role + ":" + sha256_hex(encoded);
}

Value ResearchGraph::node(const std::string& role, const std::string& identity, const std::string& label, const std::string& revision) const {
    for (const auto& r : list(config_, "roles"))
        if (str(r, "name") == role)
            return record("Node", object({{"id", identify(role, identity)}, {"role", role}, {"kind", at(r, "kind")}, {"identity", identity}, {"label", label},
                                          {"revision", revision}, {"audiences", at(config_, "source_audiences")}, {"handling_labels", at(config_, "handling_labels")}}));
    contract("the recipe has no role " + role);
}

const Value& ResearchGraph::rule(const std::string& name) const {
    for (const auto& r : list(config_, "relations"))
        if (str(r, "name") == name) return r;
    contract("the recipe has no relation " + name);
}

Value ResearchGraph::edge(const std::string& name, const std::string& source, const std::string& target, const std::string& revision, const EdgeFacts& facts) const {
    return sealed("Edge", "edge", object({{"id", {}}, {"rule", name}, {"predicate", at(rule(name), "predicate")}, {"source", source}, {"target", target},
        {"revision", revision}, {"audiences", at(config_, "source_audiences")}, {"handling_labels", at(config_, "handling_labels")}, {"confidence", facts.confidence},
        {"evidence", facts.evidence}, {"claim_status", facts.claim_status}, {"model_request_sha256", facts.model_request_sha256},
        {"valid_from", facts.valid_from}, {"valid_to", facts.valid_to}}));
}

void ResearchGraph::validate(const Value& batch) const {
    if (str(batch, "run_id") != run_id_ || str(batch, "config_digest") != config_digest_ ||
        num(batch, "sequence") != (checkpoint_.is_null() ? 0 : num(checkpoint_, "sequence") + 1) || !(at(batch, "previous_digest") == at(checkpoint_, "digest")) ||
        static_cast<long long>(canonical(batch).size()) > num(config_, "max_batch_bytes"))
        contract("the batch does not follow this graph, or is larger than graph.max_batch_bytes");
    ById nodes, edges;
    const auto known = [&](const std::string& id) { const Value* n = nodes.find(id); return n ? n : nodes_.find(id); };
    const auto ours = [&](const Value& item) {
        return at(item, "audiences") == at(config_, "source_audiences") && at(item, "handling_labels") == at(config_, "handling_labels");
    };
    size_t added = 0;
    for (const auto& candidate : list(batch, "nodes")) {
        const Value node = record("Node", candidate, "node");
        const auto& roles = list(config_, "roles");
        const auto role = std::find_if(roles.begin(), roles.end(), [&](const Value& r) { return at(r, "name") == at(node, "role"); });
        const Value* before = known(str(node, "id"));
        if (role == roles.end() || !(at(node, "kind") == at(*role, "kind")) || str(node, "id") != identify(str(node, "role"), str(node, "identity")) || !ours(node) ||
            (before && !(*before == node)))
            contract("node " + str(node, "id").substr(0, 80) + " does not fit the recipe or differs from the one kept");
        added += !before;
        nodes.put(node);
    }
    if (nodes_.items().size() + added > static_cast<size_t>(num(config_, "max_nodes"))) contract("more nodes than graph.max_nodes");
    added = 0;
    for (const auto& candidate : list(batch, "edges")) {
        const Value edge = record("Edge", candidate, "edge");
        const Value& relation = rule(str(edge, "rule"));
        const Value *source = known(str(edge, "source")), *target = known(str(edge, "target"));
        const Value* before = edges.find(str(edge, "id"));
        if (!before) before = edges_.find(str(edge, "id"));
        if (!source || !target || !(at(edge, "predicate") == at(relation, "predicate")) || !sealed_right("edge", edge) || !ours(edge) ||
            !contains(strings(relation, "source_roles"), str(*source, "role")) || !contains(strings(relation, "target_roles"), str(*target, "role")) || (before && !(*before == edge)))
            contract("an edge of " + str(edge, "rule") + " does not fit the recipe or its ends");
        const bool claim = at(relation, "semantic").as_bool();
        if (claim && (!at(config_, "capture_semantics").as_bool() || list(edge, "evidence").empty() || !has(edge, "confidence") ||
                      at(edge, "confidence").as_number() < at(config_, "semantic_min_confidence").as_number()))
            contract("a claim of " + str(edge, "rule") + " needs evidence and graph.semantic_min_confidence");
        if (has(edge, "claim_status") && !claim) contract("a trace relation is no model's claim");
        for (const auto& evidence : list(edge, "evidence")) {
            const Value* page = known(str(evidence, "document_id"));
            if (!page || !evidence_matches(evidence, *page)) contract("the evidence of " + str(edge, "rule") + " is not in the page it names");
        }
        added += !before;
        edges.put(edge);
    }
    if (edges_.items().size() + added > static_cast<size_t>(num(config_, "max_edges"))) contract("more edges than graph.max_edges");
    const auto& decided = list(batch, "identity_decisions");
    if (decided.empty()) return;
    if (std::any_of(decided.begin(), decided.end(), [](const Value& d) { return str(d, "basis") == "model_reviewed"; })) {
        if (!proof_) contract("identity decisions of AI models need the log of their calls");
        proof_(decided, checkpoint_, decisions());
    }
    ById all_nodes = nodes_, all_edges = edges_;
    for (const auto& n : nodes.items()) all_nodes.put(n);
    for (const auto& e : edges.items()) all_edges.put(e);
    validate_decisions(at(config_, "identity_resolution"), all_nodes, all_edges, decisions(), decided);
}

void ResearchGraph::apply(const Value& batch) {
    for (const auto& n : list(batch, "nodes")) nodes_.put(n);
    for (const auto& e : list(batch, "edges")) edges_.put(e);
    for (const auto& d : list(batch, "identity_decisions")) decisions_.put(d);
    checkpoint_ = checkpoint_of(batch);
}

void ResearchGraph::read() {
    const std::lock_guard lock(writing_);
    if (started_) contract("the graph has started already");
    for (const auto& batch : sink_.replay()) {
        try {
            validate(batch);
        } catch (const SpecError& e) {
            contract(e.what());
        }
        apply(batch);
    }
    started_ = true;
}

void ResearchGraph::start(const std::string& question, const Value* expected) {
    read();
    const Value first = node("intent", run_id_, question, str(config_, "profile_version"));
    const Value* kept = nodes_.find(str(first, "id"));
    if (!expected) append({first});
    else if (!(snapshot() == *expected) || !kept || !(*kept == first)) contract("the graph changed after the checkpoint; reconcile first");
    question_id_ = str(first, "id");
}

void ResearchGraph::append(const Array& nodes, const Array& edges, const Array& decisions) {
    const std::lock_guard lock(writing_);
    if (!started_) contract("the graph has not started");
    // What is known already is no news; what is known differently is refused below.
    const auto news = [](const Array& items, const ById& known) {
        Array out;
        for (const auto& item : items)
            if (const Value* kept = known.find(str(item, "id")); !kept || !(*kept == item)) out.push_back(item);
        return out;
    };
    const Array n = news(nodes, nodes_), e = news(edges, edges_), d = news(decisions, decisions_);
    if (n.empty() && e.empty() && d.empty()) return;
    Value batch;
    try {
        batch = record("Batch", object({{"schema", "chimera.graph-batch/1"}, {"run_id", run_id_}, {"config_digest", config_digest_},
            {"sequence", checkpoint_.is_null() ? 0 : num(checkpoint_, "sequence") + 1}, {"previous_digest", at(checkpoint_, "digest")}, {"nodes", n}, {"edges", e}, {"identity_decisions", d}}));
        validate(batch);
    } catch (const SpecError& error) {
        contract(error.what());
    }
    if (!(sink_.append(batch) == checkpoint_of(batch))) sink_failed("the sink acknowledged something else");
    apply(batch);
}

Value ResearchGraph::decide(const Value& given) {
    Value decision = given;
    for (const char* list : {"members", "retracts"}) {
        auto ids = strings(given, list);
        std::sort(ids.begin(), ids.end());
        decision.set(list, Array(ids.begin(), ids.end()));
    }
    for (const char* date : {"valid_from", "valid_to"})
        if (!given.has(date)) decision.set(date, {});
    decision.set("schema", "ghimera.identity-decision/1");
    decision.set("basis", "human_reviewed");
    decision = sealed("HumanDecision", "resolution", decision);
    append({}, {}, {decision});
    return decision;
}

std::string ResearchGraph::discovered(const std::string& url, const std::string& parent_id) {
    const auto& revision = str(config_, "profile_version");
    const Value source = node("source", url, url, revision);
    append({source}, {edge("discovered", str(source, "id"), parent_id, revision)});
    return str(source, "id");
}

Value ResearchGraph::document_node(const GraphDocument& d, const std::string& revision) const {
    Value page = object({{"id", {}}, {"role", "document"}, {"kind", {}}, {"identity", {}}, {"label", d.url}, {"revision", revision}, {"audiences", at(config_, "source_audiences")},
        {"handling_labels", at(config_, "handling_labels")}, {"source_url", d.url}, {"content_sha256", d.sha256}, {"text_sha256", sha256_hex(d.text)}, {"text", d.text},
        {"pdf_reading", d.pdf_reading}, {"visual_readings", image_readings(d.images)}});
    for (const auto& [key, value] : d.provenance.members()) page.set(key, value);
    if (has(page, "source_refresh")) page.set("source_refresh", record("SourceRefresh", at(page, "source_refresh"), "source_refresh"));
    const std::string identity = document_identity(page);
    for (const auto& r : list(config_, "roles"))
        if (str(r, "name") == "document") page.set("kind", at(r, "kind"));
    page.set("identity", identity);
    page.set("id", identify("document", identity));
    return record("Node", page, "document");
}

std::string ResearchGraph::document(const GraphDocument& d, const std::string& revision) {
    const Value page = document_node(d, revision), source = node("source", d.url, d.url, str(config_, "profile_version"));
    append({source, page}, {edge("retrieved", str(page, "id"), str(source, "id"), revision)});
    return str(page, "id");
}

std::map<std::string, std::string> ResearchGraph::plan(const Value& plan, const std::string& revision) {
    std::map<std::string, std::string> searches;
    std::map<std::string, Value> asked;
    Array nodes, edges;
    for (const auto& raw : list(plan, "questions")) {
        const Value q = record("Question", raw, "question");
        nodes.push_back(node("question", question_id() + ":" + str(q, "id") + ":" + str(q, "text"), str(q, "text"), revision));
        edges.push_back(edge("question_for", str(nodes.back(), "id"), question_id(), revision));
        asked[str(q, "id")] = nodes.back();
    }
    append(nodes, edges);
    for (const auto& raw : list(plan, "queries")) {
        const Value q = record("SearchQuery", raw, "query");
        const Value search = node("query", question_id() + ":" + digest(q), str(q, "text"), revision);
        edges.clear();
        for (const auto& id : strings(q, "question_ids")) {
            if (!asked.count(id)) contract("a search is for a question that is not in the plan");
            edges.push_back(edge("query_for", str(search, "id"), str(asked[id], "id"), revision));
        }
        append({search}, edges);
        searches[digest(q)] = str(search, "id");
    }
    return searches;
}

// ── who is who ──────────────────────────────────────────────────────────────
Array active_decisions(const Array& decisions) {
    Array active;
    std::set<std::string> seen;
    for (const auto& d : decisions) {
        if (!seen.insert(str(d, "id")).second) throw SpecError("identity history repeats a decision");
        for (const auto& id : strings(d, "retracts")) {
            const auto found = std::find_if(active.begin(), active.end(), [&](const Value& a) { return str(a, "id") == id; });
            if (found == active.end()) throw SpecError("a reversal must name currently active prior decisions");
            active.erase(found);
        }
        if (str(d, "operation") != "retract") active.push_back(d);
    }
    return active;
}

namespace {

// Names joined into groups; each group goes by its smallest id.
class Groups {
public:
    explicit Groups(const Array& nodes) { for (const auto& n : nodes) parent_[str(n, "id")] = str(n, "id"); }
    bool has(const std::string& id) const { return parent_.count(id); }
    std::string key(std::string id) const {
        while (parent_.at(id) != id) id = parent_.at(id);
        return id;
    }
    void join(const std::string& a, const std::string& b) {
        const std::string x = key(a), y = key(b);
        parent_[std::max(x, y)] = std::min(x, y);
    }
    std::map<std::string, std::vector<std::string>> members() const {
        std::map<std::string, std::vector<std::string>> out;
        for (const auto& [id, parent] : parent_) out[key(id)].push_back(id);
        return out;
    }

private:
    std::map<std::string, std::string> parent_;
};

const std::string kFirstDay = "0001-01-01", kLastDay = "9999-12-31";
std::string day_beside(const std::string& date, int step) {
    using namespace std::chrono;
    const year_month_day day{sys_days{year(std::stoi(date.substr(0, 4))) / month(std::stoul(date.substr(5, 2))) / std::chrono::day(std::stoul(date.substr(8, 2)))} + days(step)};
    char out[16];
    std::snprintf(out, sizeof out, "%04d-%02u-%02u", int(day.year()), unsigned(day.month()), unsigned(day.day()));
    return out;
}

bool holds(const Value& decision, const Value& as_of) {
    if (as_of.is_null()) return !has(decision, "valid_from") && !has(decision, "valid_to");
    return (!has(decision, "valid_from") || as_of.as_string() >= str(decision, "valid_from")) && (!has(decision, "valid_to") || as_of.as_string() <= str(decision, "valid_to"));
}

}  // namespace

Value resolve_identities(const Array& nodes, const Array& decisions, const Value& as_of) {
    const Array active = active_decisions(decisions);
    Array chosen;
    for (const auto& d : active)
        if (holds(d, as_of)) chosen.push_back(d);
    Groups groups(nodes);
    for (const auto& d : chosen) {
        const auto members = strings(d, "members");
        for (const auto& m : members)
            if (!groups.has(m)) throw SpecError("identity decision requires its original source-local nodes");
        if (str(d, "operation") == "merge")
            for (size_t i = 1; i < members.size(); ++i) groups.join(members[0], members[i]);
    }
    for (const auto& d : chosen) {
        if (str(d, "operation") != "split") continue;
        std::vector<std::string> keys;
        for (const auto& m : strings(d, "members")) keys.push_back(groups.key(m));
        if (!distinct(keys)) throw SpecError("merge conflicts with an active reviewed split in this period");
    }
    Array identities, ids;
    for (const auto& [first, members] : groups.members()) {
        std::vector<std::string> by;
        for (const auto& d : chosen)
            if (str(d, "operation") == "merge" && subset(strings(d, "members"), members)) by.push_back(str(d, "id"));
        std::sort(by.begin(), by.end());
        identities.push_back(object({{"representative", first}, {"members", Array(members.begin(), members.end())}, {"decision_ids", Array(by.begin(), by.end())},
                                     {"status", members.size() > 1 ? "reviewed_resolution" : "source_local"}}));
    }
    for (const auto& d : chosen) ids.push_back(at(d, "id"));
    return record("ResolutionView", object({{"schema", "ghimera.identity-resolution-view/1"}, {"as_of", as_of}, {"identities", identities}, {"active_decision_ids", ids},
                                            {"omitted_temporal_decisions", as_of.is_null() ? active.size() - chosen.size() : 0}}));
}

void validate_decisions(const Value& policy, const ById& nodes, const ById& edges, const Array& before, const Array& added) {
    if (added.empty()) return;
    if (policy.is_null() || static_cast<long long>(before.size() + added.size()) > num(policy, "max_decisions"))
        throw SpecError("identity resolution is absent or exceeds its configured history bound");
    Array history = before;
    for (const auto& raw : added) {
        const Value d = record("Decision", raw, "decision");
        const ById active(active_decisions(history));
        auto members = strings(d, "members");
        const bool whole = members.empty();
        for (const auto& id : strings(d, "retracts")) {
            const Value* prior = active.find(id);
            if (!prior) throw SpecError("identity decision identity or reversal references do not match");
            for (const auto& m : strings(*prior, "members"))
                if (whole && !contains(members, m)) members.push_back(m);
        }
        const auto roles = strings(policy, "roles");
        std::set<std::string> kinds;
        for (const auto& m : members) kinds.insert(nodes.find(m) ? str(*nodes.find(m), "role") : "");
        if (!sealed_right("resolution", d) || static_cast<long long>(list(d, "members").size()) > num(policy, "max_members_per_decision") ||
            static_cast<long long>(list(d, "evidence").size()) > num(policy, "max_evidence_per_decision") ||
            static_cast<long long>(py_len(str(d, "reason"))) > num(policy, "max_reason_chars") || kinds.size() != 1 || !contains(roles, *kinds.begin()))
            throw SpecError("identity decisions require bounded same-role observed members");
        for (const auto& m : members) {
            const auto& seen = edges.items();
            if (std::none_of(seen.begin(), seen.end(), [&](const Value& e) { return str(e, "target") == m && !list(e, "evidence").empty(); }))
                throw SpecError("identity member has no source-backed observation");
            const auto& name = str(*nodes.find(m), "label");
            const auto& quotes = list(d, "evidence");
            if (std::none_of(quotes.begin(), quotes.end(), [&](const Value& e) { return str(e, "quote").find(name) != std::string::npos; }))
                throw SpecError("review evidence must identify each original surface");
        }
        for (const auto& e : list(d, "evidence")) {
            const Value* page = nodes.find(str(e, "document_id"));
            if (!page || !evidence_matches(e, *page)) throw SpecError("identity decision evidence does not bind retained source content");
        }
        history.push_back(d);
        // Every day on which the set of decisions that hold can change.
        std::set<std::string> days{kFirstDay, kLastDay};
        for (const auto& a : active_decisions(history))
            for (const char* key : {"valid_from", "valid_to"})
                if (const auto& day = str(a, key); !day.empty()) {
                    days.insert(day);
                    if (day > kFirstDay) days.insert(day_beside(day, -1));
                    if (day < kLastDay) days.insert(day_beside(day, 1));
                }
        for (const auto& day : days) resolve_identities(nodes.items(), history, day);
    }
}

Value identity_questions(const Value& policy, const Array& nodes, const Array& edges) {
    const auto refuse = [](const char* why) { throw Refused("research_contract", why); };
    const ById by_id(nodes);
    if (by_id.items().size() != nodes.size()) refuse("a node appears twice");
    for (const auto& e : edges)
        if (!by_id.find(str(e, "source")) || !by_id.find(str(e, "target"))) refuse("a claim names a node that is not there");
    Groups links(nodes);
    std::map<std::pair<std::string, std::string>, std::string> names;
    std::vector<std::string> same_name;
    for (const auto& n : nodes) {
        const auto [first, fresh] = names.emplace(std::pair(str(n, "role"), str(n, "label")), str(n, "id"));
        if (fresh) continue;
        links.join(first->second, str(n, "id"));
        same_name.push_back(first->second);
    }
    const auto alias_rules = strings(policy, "alias_rules"), exclusive = strings(policy, "exclusive_relations");
    std::vector<const Value*> aliases;
    int cross_role = 0;
    for (const auto& e : edges) {
        if (!contains(alias_rules, str(e, "rule"))) continue;
        if (!has(e, "claim_status") || list(e, "evidence").empty()) refuse("an alias without a model's claim and evidence");
        if (!(at(*by_id.find(str(e, "source")), "role") == at(*by_id.find(str(e, "target")), "role"))) { ++cross_role; continue; }
        links.join(str(e, "source"), str(e, "target"));
        aliases.push_back(&e);
    }
    Array groups;
    std::map<std::string, std::string> subject;
    size_t omitted_groups = 0, omitted_members = 0;
    for (const auto& [key, members] : links.members()) {
        if (members.size() < 2) continue;
        if (static_cast<long long>(members.size()) > num(policy, "max_members_per_group") || static_cast<long long>(groups.size()) >= num(policy, "max_groups")) {
            ++omitted_groups, omitted_members += members.size();
            continue;  // never a group that hides some of its members
        }
        Array bases;
        if (std::any_of(same_name.begin(), same_name.end(), [&](const auto& id) { return links.key(id) == key; })) bases.push_back("exact_surface_and_role");
        std::vector<std::string> ids;
        for (const Value* e : aliases)
            if (links.key(str(*e, "source")) == key) ids.push_back(str(*e, "id"));
        std::sort(ids.begin(), ids.end());
        if (!ids.empty()) bases.push_back("model_asserted_alias");
        groups.push_back(sealed("IdentityGroup", "identity", object({{"id", {}}, {"role", at(*by_id.find(members[0]), "role")}, {"node_ids", Array(members.begin(), members.end())},
            {"bases", bases}, {"alias_relation_ids", Array(ids.begin(), ids.end())}, {"status", "unresolved"}})));
        for (const auto& m : members) subject[m] = str(groups.back(), "id");
    }
    const auto named = [&](const std::string& id) { const auto found = subject.find(id); return found == subject.end() ? id : found->second; };
    struct Claim { const Value* edge; std::string from, to; bool open; };
    std::map<std::pair<std::string, std::string>, std::vector<Claim>> buckets;
    for (const auto& e : edges) {
        if (!contains(exclusive, str(e, "rule"))) continue;
        Claim claim{&e, kFirstDay, kLastDay, !has(e, "valid_from") || !has(e, "valid_to")};
        for (auto [key, into] : {std::pair("valid_from", &claim.from), std::pair("valid_to", &claim.to)}) {
            if (const auto& day = str(e, key); has(e, key) && !day.empty()) {
                try {
                    record("Day", object({{"day", day}}));
                } catch (const SpecError&) {
                    refuse("a claim's date is no date");
                }
                *into = day;
            } else if (has(e, key)) refuse("a claim's date is no date");
        }
        if (claim.from > claim.to) refuse("a claim's dates run backwards");
        buckets[{str(e, "rule"), named(str(e, "source"))}].push_back(claim);
    }
    Array disputes;
    size_t total = 0, omitted = 0;
    long long examined = 0;
    for (auto& [about, claims] : buckets) {
        total += claims.size() * (claims.size() - 1) / 2;
        std::sort(claims.begin(), claims.end(), [](const Claim& a, const Claim& b) { return str(*a.edge, "id") < str(*b.edge, "id"); });
        for (size_t i = 0; i < claims.size(); ++i)
            for (size_t j = i + 1; j < claims.size() && examined < num(policy, "max_pair_checks"); ++j) {
                ++examined;
                const Claim &a = claims[i], &b = claims[j];
                if (named(str(*a.edge, "target")) == named(str(*b.edge, "target")) || a.to < b.from || b.to < a.from) continue;
                if ((a.open || b.open) && str(policy, "unknown_time_policy") == "skip") continue;
                if (static_cast<long long>(disputes.size()) >= num(policy, "max_disputes")) { ++omitted; continue; }
                disputes.push_back(sealed("Dispute", "dispute", object({{"id", {}}, {"rule", about.first}, {"subject_reference", about.second}, {"left_relation_id", at(*a.edge, "id")},
                    {"right_relation_id", at(*b.edge, "id")}, {"basis", a.open || b.open ? "unknown_time" : "known_overlap"}, {"status", "unresolved"}})));
            }
    }
    return record("IdentityView", object({{"schema", "ghimera.identity-view/1"}, {"policy_digest", digest(policy)}, {"scope", "selected_planning_population"}, {"groups", groups},
        {"disputes", disputes}, {"omitted_groups", omitted_groups}, {"omitted_members", omitted_members}, {"omitted_disputes", omitted}, {"examined_pairs", examined},
        {"omitted_pairs", static_cast<long long>(total) - examined}, {"cross_role_aliases", cross_role}}));
}

namespace {
bool add(std::vector<std::string>& to, const std::vector<std::string>& more) {
    const size_t before = to.size();
    for (const auto& id : more)
        if (!contains(to, id)) to.push_back(id);
    return to.size() != before;
}
}  // namespace

IdentitySelection::IdentitySelection(const Value& policy, const Array& nodes, const Array& edges, const Array& decisions)
    : view_(policy.is_null() ? Value() : identity_questions(policy, nodes, edges)), edges_(edges) {
    for (const auto& n : nodes) ranks_.emplace(str(n, "id"), ranks_.size());
    for (const auto& g : list(view_, "groups"))
        for (const auto& id : strings(g, "node_ids")) groups_[id] = &g;
    for (const auto& d : decisions) add(resolved_, strings(d, "members"));
    for (const auto& id : resolved_)
        if (!ranks_.count(id)) throw SpecError("resolved planning history requires its entire original population");
}

Unit IdentitySelection::close(const Unit& unit) const {
    Unit out;
    add(out.nodes, unit.nodes), add(out.edges, unit.edges);
    for (const auto& id : unit.edges) add(out.nodes, {str(*edges_.find(id), "source"), str(*edges_.find(id), "target")});
    for (bool changed = true; changed;) {
        changed = std::any_of(out.nodes.begin(), out.nodes.end(), [&](const auto& id) { return contains(resolved_, id); }) && add(out.nodes, resolved_);
        const auto seen = out.nodes;
        for (const auto& id : seen)
            if (const auto g = groups_.find(id); g != groups_.end()) {
                changed |= add(out.nodes, strings(*g->second, "node_ids"));
                changed |= add(out.edges, strings(*g->second, "alias_relation_ids"));
            }
    }
    return out;
}

std::vector<Unit> IdentitySelection::questions() const {
    std::vector<Unit> units;
    const auto offer = [&](Unit unit) { if (std::find(units.begin(), units.end(), unit) == units.end()) units.push_back(std::move(unit)); };
    for (const auto& g : list(view_, "groups")) offer({strings(g, "node_ids"), strings(g, "alias_relation_ids")});
    if (!resolved_.empty()) offer(close({resolved_, {}}));
    for (const auto& d : list(view_, "disputes")) offer(close({{}, {str(d, "left_relation_id"), str(d, "right_relation_id")}}));
    // The smallest whole question first; of equals, the one with the newest name.
    const auto order = [&](const Unit& u) {
        size_t newest = 0;
        for (const auto& id : u.nodes) newest = std::max(newest, ranks_.at(id));
        return std::tuple(u.nodes.size(), -static_cast<long long>(newest), u.edges.size(), u.nodes, u.edges);
    };
    std::sort(units.begin(), units.end(), [&](const Unit& a, const Unit& b) { return order(a) < order(b); });
    return units;
}

// ── pictures ────────────────────────────────────────────────────────────────
Value image_reading(const Value& raw) {
    const Value image = record("Image", raw, "image");
    Array spans;
    std::string text;
    size_t cursor = 0;
    const auto span = [&](const std::string& words, const char* basis, const Value& regions) {
        const size_t end = cursor + py_len(words);
        spans.push_back(object({{"start", cursor}, {"end", end}, {"quote", words}, {"basis", basis}, {"regions", regions}}));
        text += (text.empty() ? "" : "\n\n") + words;
        cursor = end + 2;
    };
    for (const auto& s : list(at(image, "ocr"), "spans")) span(str(s, "text"), "image_ocr", Array{at(s, "region")});
    const Value& found = at(image, "interpretation");
    for (const auto& claim : list(found, "claims")) span(str(claim, "text"), "reviewed_visual_claim", at(claim, "regions"));
    if (spans.empty()) return {};
    const Value &candidate = at(image, "candidate"), &crop = at(candidate, "pdf_crop");
    return record("VisualReading", object({{"schema", "ghimera.graph-visual-reading/1"}, {"image_sha256", at(image, "sha256")}, {"parent_sha256", at(candidate, "parent_sha256")},
        {"parent_url", at(candidate, "parent_url")}, {"source_url", at(image, "final_url")}, {"config_sha256", at(image, "config_sha256")}, {"ocr_sha256", wire_digest(at(image, "ocr"))},
        {"interpretation_sha256", found.is_null() ? Value() : Value(wire_digest(found))}, {"text", text}, {"spans", spans},
        {"pdf_page_index", at(crop, "page_index")}, {"pdf_region", at(crop, "region")}}));
}

Value pdf_reading(const Value& transcription) {
    Array pages;
    std::string text;
    size_t start = 0;
    for (const auto& one : list(transcription, "pages")) {
        const Value &page = at(one, "page"), &calls = at(one, "calls");
        std::string words;
        for (const auto& line : list(at(one, "proposal"), "lines")) words += (words.empty() ? "" : "\n") + line.as_string();
        const auto end = start + py_len(words);
        pages.push_back(object({{"page_index", at(page, "page_index")}, {"start", start}, {"end", end}, {"text_sha256", sha256_hex(words)}, {"image_sha256", at(page, "image_sha256")},
                                {"transcription_call_sha256", ghn::record::digest(calls.as_array().at(0))}, {"review_call_sha256", ghn::record::digest(calls.as_array().at(1))}}));
        text += (text.empty() ? "" : "\n\n") + words;
        start = end + 2;
    }
    return record("PdfReading", object({{"schema", "ghimera.graph-pdf-reading/1"}, {"source_sha256", at(transcription, "source_sha256")}, {"text_sha256", sha256_hex(text)},
                                        {"config_sha256", ghn::record::digest(at(transcription, "config"))}, {"pages", pages}}));
}

Array image_readings(const Array& images) {
    Array out;
    for (const auto& image : images)
        if (Value reading = image_reading(image); !reading.is_null()) out.push_back(std::move(reading));
    return out;
}

void ResearchGraph::show_pictures(const std::string& document_id) {
    const Value& policy = at(config_, "visual_projection");
    const Value* page = find(document_id);
    if (policy.is_null() || !page || str(*page, "role") != "document") contract("pictures need graph.visual_projection and a page that is in the graph");
    constexpr const char* revision = "ghimera.visual-observation/1";
    const Array readings = list(*page, "visual_readings");  // appending moves the page
    for (const auto& reading : readings) {
        const auto& spans = list(reading, "spans");
        if (static_cast<long long>(spans.size()) > num(policy, "max_spans_per_image") || static_cast<long long>(py_len(str(reading, "text"))) > num(policy, "max_reading_chars"))
            contract("a picture's reading exceeds graph.visual_projection's limits");
        Array nodes, edges;
        for (size_t i = 0; i < spans.size(); ++i) {
            nodes.push_back(node(str(policy, "observation_role"), document_id + ":" + digest(reading) + ":" + std::to_string(i), str(spans[i], "quote"), revision));
            edges.push_back(edge(str(policy, "evidence_rule"), document_id, str(nodes.back(), "id"), revision, {.evidence = Array{picture_evidence(document_id, reading, i)}}));
        }
        append(nodes, edges);
    }
}

}  // namespace ghn::graph
