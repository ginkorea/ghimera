// What the next plan sees of the graph: names, relations, gaps and open questions that fit the recipe's limits,
// rebuilt from the run's log each time. A quote is shown whole or not at all, and what is left out is counted.
#include <algorithm>
#include <map>
#include <set>

#include "graph_jobs.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn::graph {
namespace {

[[noreturn]] void refuse(const std::string& why) { throw Refused("research_contract", why); }
void need(bool holds, const char* why) { if (!holds) refuse(why); }

// By key, in the order first seen; a later value takes the earlier one's place.
class Latest {
public:
    void put(const std::string& key, Value value) {
        const auto [found, fresh] = at_.emplace(key, items_.size());
        if (fresh) items_.push_back(std::move(value));
        else items_[found->second] = std::move(value);
    }
    const Value* find(const std::string& key) const {
        const auto found = at_.find(key);
        return found == at_.end() ? nullptr : &items_[found->second];
    }
    const Array& items() const { return items_; }

private:
    Array items_;
    std::map<std::string, size_t> at_;
};

size_t quote_chars(const Array& evidence) {
    size_t n = 0;
    for (const auto& e : evidence) n += py_len(str(e, "quote"));
    return n;
}
size_t evidence_chars(const Array& entities, const Array& relations, const Array& gaps) {
    size_t n = 0;
    for (const auto& e : entities) n += py_len(str(at(e, "evidence"), "quote"));
    for (const auto& r : relations) n += quote_chars(list(r, "evidence"));
    for (const auto& g : gaps) {
        n += static_cast<size_t>(num(at(at(g, "selection"), "context"), "selected_chars"));
        for (const auto& f : list(g, "coverage_findings"))
            if (str(f, "kind") == "mention") n += py_len(str(f, "surface"));
            else for (const char* part : {"source", "target", "evidence"}) n += py_len(str(at(f, part), "surface"));
    }
    return n;
}
size_t history_chars(const Array& history) {
    size_t n = 0;
    for (const auto& d : history) n += quote_chars(list(d, "evidence"));
    return n;
}

Value source_of(const Value& seen) {
    return object({{"document_id", at(seen, "graph_document_id")}, {"source_url", at(seen, "source_url")}, {"document_sha256", at(seen, "document_sha256")}, {"text_sha256", at(seen, "text_sha256")}});
}

}  // namespace

Value planning_view(const Recipe& recipe, const Array& rows) {
    const Value& policy = recipe.planning;
    if (policy.is_null()) return {};
    const char version = str(policy, "schema").back();
    const auto plans = check_selection_rows(recipe, rows);
    const auto plan_of = [&](const std::string& id) { const auto found = plans.find(id); return found == plans.end() ? Value() : found->second; };
    const auto roles = strings(policy, "entity_roles"), rules = strings(policy, "relation_rules");
    Latest entities, relations, sources, gaps;
    for (const auto& row : rows) {
        if (const Value &plan = at(row, "semantic_selection"), &context = at(plan, "context"); num(context, "omitted_chars") && num(policy, "max_gaps")) {
            const Value source = object({{"document_id", at(plan, "graph_document_id")}, {"source_url", at(context, "source_url")}, {"document_sha256", at(context, "source_sha256")}, {"text_sha256", at(context, "text_sha256")}});
            const std::string id = "gap:" + digest(plan);
            sources.put(str(source, "document_id"), source);
            gaps.put(id, record("SelectionGap", object({{"kind", "semantic_selection"}, {"id", id}, {"source", source}, {"start", 0}, {"end", at(context, "total_chars")}, {"omitted_chars", at(context, "omitted_chars")}, {"selection", plan}})));
        }
        if (const Value& failed = at(row, "semantic_refusal"); !failed.is_null() && version >= '4') {
            const Value source = source_of(failed);
            const std::string id = "gap:" + wire_digest(row);
            sources.put(str(source, "document_id"), source);
            gaps.put(id, record("RefusalGap", object({{"kind", "semantic_refusal"}, {"id", id}, {"source", source}, {"start", at(failed, "start")}, {"end", at(failed, "end")}, {"omitted_chars", at(failed, "omitted_chars")},
                {"refusal", at(row, "refusal")}, {"phase", at(failed, "phase")}, {"observation_sequence", at(row, "sequence")}, {"refusal_digest", digest(failed)},
                {"proposal_digest", has(failed, "proposal") ? Value(digest(at(failed, "proposal"))) : Value()}, {"review_sequences", at(failed, "review_sequences").is_null() ? Value::array() : at(failed, "review_sequences")},
                {"continued", at(failed, "continued")}, {"selection", plan_of(str(failed, "graph_document_id"))}})));
        }
        const Value& window = at(row, "semantic_window");
        if (window.is_null()) continue;
        const Value source = source_of(window);
        sources.put(str(source, "document_id"), source);
        const Value &review = at(window, "review"), &call = at(review, "model_call");
        const auto left_out = [&](const char* key) { return list(window, key).size(); };
        if (num(policy, "max_gaps") && !call.is_null() && (str(review, "coverage") != "adequate" || left_out("excluded_mentions") || left_out("excluded_relations") || left_out("held_edges") || num(window, "omitted_chars"))) {
            const std::string id = "gap:" + digest(window);
            gaps.put(id, record("CoverageGap", object({{"id", id}, {"source", source}, {"start", at(window, "start")}, {"end", at(window, "end")}, {"coverage", at(review, "coverage")}, {"coverage_reason", at(review, "coverage_reason")},
                {"coverage_findings", list(review, "coverage_findings")}, {"excluded_mentions", left_out("excluded_mentions")}, {"excluded_relations", left_out("excluded_relations")}, {"held_edges", left_out("held_edges")},
                {"omitted_chars", at(window, "omitted_chars")}, {"review_request_sha256", at(call, "request_sha256")}, {"review_model_id", at(at(call, "service"), "model_id")},
                {"review_model_revision", at(at(call, "service"), "revision")}, {"selection", plan_of(str(source, "document_id"))}})));
        }
        const ById admitted(list(window, "nodes"));
        for (const auto& e : list(window, "entities"))
            if (const Value& node = at(e, "node"); admitted.find(str(node, "id")) && contains(roles, str(node, "role")))
                entities.put(str(node, "id"), object({{"node", node}, {"evidence", at(e, "evidence")}, {"confidence", at(e, "confidence")}}));
        for (const auto& edge : list(window, "edges"))
            if (contains(rules, str(edge, "rule")) && has(edge, "claim_status")) relations.put(str(edge, "id"), edge);
    }
    for (const auto& r : relations.items()) need(entities.find(str(r, "source")) && entities.find(str(r, "target")), "a relation's end is not among the names");
    const Array decisions = version == '5' ? acknowledged_history(rows) : Array{};
    const std::string population = digest(record("Population", object({{"entities", entities.items()}, {"relations", relations.items()}, {"sources", sources.items()}, {"gaps", gaps.items()}, {"decisions", decisions}})));
    const size_t all_chars = evidence_chars(entities.items(), relations.items(), gaps.items());
    const Value& questions = at(policy, "identity");
    const bool identity_first = str(policy, "selection") == "identity_first";
    std::optional<IdentitySelection> selector;
    if (identity_first || version == '5') {
        Array nodes;
        for (const auto& e : entities.items()) nodes.push_back(at(e, "node"));
        selector.emplace(identity_first ? questions : Value(), nodes, relations.items(), decisions);
    }

    struct Choice {
        std::vector<std::string> nodes, edges;
        Array gaps;
    } chosen;
    const auto view = [&](const Choice& c) {
        Array picked, nodes, claims, shown;
        std::set<std::string> used;
        for (const auto& id : c.nodes) picked.push_back(*entities.find(id)), nodes.push_back(at(picked.back(), "node")), used.insert(str(at(picked.back(), "evidence"), "document_id"));
        for (const auto& id : c.edges) {
            claims.push_back(*relations.find(id));
            for (const auto& e : list(claims.back(), "evidence")) used.insert(str(e, "document_id"));
        }
        for (const auto& g : c.gaps) used.insert(str(at(g, "source"), "document_id"));
        // The decisions come whole or not at all.
        const bool whole = std::all_of(decisions.begin(), decisions.end(), [&](const Value& d) { return subset(strings(d, "members"), c.nodes); });
        const Array history = whole ? decisions : Array{};
        for (const auto& d : history)
            for (const auto& e : list(d, "evidence")) used.insert(str(e, "document_id"));
        for (const auto& s : sources.items())
            if (used.count(str(s, "document_id"))) shown.push_back(s);
        Value out = object({{"schema", std::string("ghimera.planning-graph/") + version}, {"policy_digest", digest(policy)}, {"population_digest", population}, {"entities", picked}, {"relations", claims}, {"sources", shown},
            {"omitted_entities", entities.items().size() - picked.size()}, {"omitted_relations", relations.items().size() - claims.size()}, {"omitted_evidence_chars", all_chars - evidence_chars(picked, claims, c.gaps)}});
        if (!c.gaps.empty()) out.set("gaps", c.gaps);
        if (gaps.items().size() > c.gaps.size()) out.set("omitted_gaps", gaps.items().size() - c.gaps.size());
        if (!questions.is_null()) out.set("identity", identity_questions(questions, nodes, claims));
        if (version == '5') out.set("resolved", resolve_identities(nodes, history, at(policy, "resolved_as_of")));
        if (!history.empty()) out.set("resolution_history", history);
        if (decisions.size() > history.size()) out.set("omitted_resolution_decisions", decisions.size() - history.size());
        return out;
    };
    const auto fits = [&](const Choice& c) {
        if (static_cast<long long>(c.nodes.size()) > num(policy, "max_entities") || static_cast<long long>(c.edges.size()) > num(policy, "max_relations") || static_cast<long long>(c.gaps.size()) > num(policy, "max_gaps")) return false;
        const Value v = view(c);
        return static_cast<long long>(evidence_chars(list(v, "entities"), list(v, "relations"), c.gaps) + history_chars(list(v, "resolution_history"))) <= num(policy, "max_evidence_chars") &&
               static_cast<long long>(py_len(wire(v))) <= num(policy, "max_context_chars");
    };
    const auto take = [&](const Unit& unit) {
        Choice next = chosen;
        for (const auto& id : unit.nodes) if (!contains(next.nodes, id)) next.nodes.push_back(id);
        for (const auto& id : unit.edges) if (!contains(next.edges, id)) next.edges.push_back(id);
        if (selector) {
            Unit closed = selector->close({next.nodes, next.edges});
            next.nodes = std::move(closed.nodes), next.edges = std::move(closed.edges);
        }
        if (fits(next)) chosen = std::move(next);
    };
    need(fits(chosen), "even an empty view exceeds research.graph_context.max_context_chars");
    if (selector)
        for (const auto& unit : selector->questions()) take(unit);
    for (auto gap = gaps.items().rbegin(); gap != gaps.items().rend(); ++gap) {
        Choice next = chosen;
        next.gaps.push_back(*gap);
        if (fits(next)) chosen = std::move(next);
    }
    // The newest first: relations with both their names, then names that stand alone.
    for (auto r = relations.items().rbegin(); r != relations.items().rend(); ++r) take({{str(*r, "source"), str(*r, "target")}, {str(*r, "id")}});
    for (auto e = entities.items().rbegin(); e != entities.items().rend(); ++e)
        if (const auto& id = str(at(*e, "node"), "id"); !contains(chosen.nodes, id)) take({{id}, {}});
    return record("PlanningGraph", view(chosen), "planning view");
}

void check_planning_view(const Recipe& recipe, const Value& raw, const std::vector<GraphDocument>& documents) {
    const Value &policy = recipe.planning, &semantics = recipe.semantics;
    need(policy.is_null() == raw.is_null(), "a planning view and its policy go together");
    if (policy.is_null()) return;
    Value view;
    try {
        view = record("PlanningGraph", raw, "planning view");
        const auto &entities = list(view, "entities"), &relations = list(view, "relations"), &gaps = list(view, "gaps"), &history = list(view, "resolution_history");
        Array nodes;
        for (const auto& e : entities) nodes.push_back(at(e, "node"));
        const auto within = [&](size_t n, const char* limit) { return static_cast<long long>(n) <= num(policy, limit); };
        need(str(view, "policy_digest") == digest(policy) && str(view, "schema").back() == str(policy, "schema").back() && within(entities.size(), "max_entities") && within(relations.size(), "max_relations") &&
                 within(gaps.size(), "max_gaps") && within(evidence_chars(entities, relations, gaps) + history_chars(history), "max_evidence_chars") && within(py_len(wire(view)), "max_context_chars"),
             "the planning view is of another policy or over its limits");
        for (const auto& n : nodes) need(contains(strings(policy, "entity_roles"), str(n, "role")), "the planning view has a role that the policy does not");
        for (const auto& r : relations) need(contains(strings(policy, "relation_rules"), str(r, "rule")), "the planning view has a relation that the policy does not");
        need(!has(policy, "identity") || at(view, "identity") == identity_questions(at(policy, "identity"), nodes, relations), "the planning view's identity questions changed");
        need(!has(view, "resolved") || at(view, "resolved") == resolve_identities(nodes, history, at(policy, "resolved_as_of")), "the planning view's resolved names changed");

        std::map<std::string, const GraphDocument*> held;
        for (const auto& s : list(view, "sources")) {
            for (const auto& d : documents)
                if (d.url == str(s, "source_url") && d.sha256 == str(s, "document_sha256") && sha256_hex(d.text) == str(s, "text_sha256")) held.emplace(str(s, "document_id"), &d);
            need(held.count(str(s, "document_id")), "a source of the planning view is not kept");
        }
        const auto bound = [&](const Array& evidence) {
            for (const auto& e : evidence) {
                const GraphDocument& d = *held.at(str(e, "document_id"));
                need(evidence_matches(e, object({{"role", "document"}, {"content_sha256", d.sha256}, {"text", d.text}, {"pdf_reading", d.pdf_reading}, {"visual_readings", image_readings(d.images)}})),
                     "a quote of the planning view is not in its page");
            }
        };
        for (const auto& e : entities) {
            bound({at(e, "evidence")});
            need(at(at(e, "node"), "label") == at(at(e, "evidence"), "quote"), "a name of the planning view is not its quote");
        }
        for (const auto& r : relations) bound(list(r, "evidence"));
        for (const auto& d : history) bound(list(d, "evidence"));
        for (const auto& g : gaps) {
            const GraphDocument& d = *held.at(str(at(g, "source"), "document_id"));
            const auto total = static_cast<long long>(py_len(d.text)), start = num(g, "start"), end = num(g, "end"), omitted = num(g, "omitted_chars");
            const auto& kind = str(g, "kind");
            const Value &selection = at(g, "selection"), &context = at(selection, "context");
            need(start < end && end <= total, "a gap of the planning view is outside its page");
            if (selection.is_null()) need(omitted == 0 || omitted == total - end, "a gap of the planning view omits other text than is after it");
            else {
                need(!semantics.is_null() && at(at(g, "source"), "document_id") == at(selection, "graph_document_id"), "a gap of the planning view has another page's passages");
                check_selection(selection, d, semantics);
                const auto& windows = list(context, "windows");
                size_t matches = 0, place = 0;
                for (size_t i = 0; i < windows.size(); ++i)
                    if (num(windows[i], "start") == start && num(windows[i], "end") == end) ++matches, place = i;
                need(kind == "semantic_selection" || (matches == 1 && omitted == (place + 1 == windows.size() ? num(context, "omitted_chars") : 0)), "a gap of the planning view is no chosen passage");
            }
            if (kind == "semantic_refusal") {
                const Value& failure = at(semantics, "failure");
                need(!failure.is_null() && (!at(g, "continued").as_bool() || contains(strings(failure, "allowed_refusals"), str(g, "refusal"))), "a failure in the planning view is not one the recipe allows");
            }
            if (const auto& findings = list(g, "coverage_findings"); !findings.empty()) {
                need(!semantics.is_null() && str(g, "coverage") == "incomplete", "missed items need an incomplete coverage");
                const Value citation = window_citation(d, static_cast<size_t>(start), static_cast<size_t>(end));
                check_findings(semantics, findings, str(citation, "quote"), citation_id(citation));
            }
        }
    } catch (const SpecError& e) {
        refuse(e.what());
    } catch (const Refused& e) {
        refuse(e.what());
    }
}

void check_planning_rows(const Recipe& recipe, const Array& rows) {
    const auto revision = [&](const Value& view) {
        ai::PromptInput prompt{"plan", "", {}, object({{"graph_context", view}})};
        prompt.reuses_kept_pages = recipe.retained_evidence;
        return ai::prompt_revision(prompt, false);
    };
    for (size_t i = 0; i < rows.size(); ++i) {
        if (str(rows[i], "event") != "plan") continue;
        const Value &view = at(rows[i], "planning_graph"), &call = at(rows[i], "model_call");
        if (!(view == planning_view(recipe, Array(rows.begin(), rows.begin() + static_cast<long>(i))))) throw SpecError("planning graph must replay exactly from earlier acknowledged assertions");
        if (!view.is_null() && !call.is_null() && (!(at(call, "service") == recipe.service("planner")) || str(call, "task") != "plan" || str(call, "prompt_revision") != revision(view)))
            throw SpecError("graph-aware planning calls must bind their configured planner");
    }
}

std::vector<std::string> references(const Value& view) {
    std::vector<std::string> out;
    for (const auto& e : list(view, "entities")) out.push_back(str(at(e, "node"), "id"));
    for (const char* key : {"relations", "gaps", "resolution_history"})
        for (const auto& item : list(view, key)) out.push_back(str(item, "id"));
    for (const char* key : {"groups", "disputes"})
        for (const auto& item : list(at(view, "identity"), key)) out.push_back(str(item, "id"));
    return out;
}

}  // namespace ghn::graph
