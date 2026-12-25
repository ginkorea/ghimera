// Whether two names are one, asked of one AI and checked by another. Only pairs whose sameness, roles and dates
// are all supported by the pages' own words become decisions, and each can be taken back.
#include <algorithm>
#include <map>
#include <set>

#include "chars.hpp"
#include "graph_jobs.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn::graph {
namespace {

[[noreturn]] void refuse(const std::string& why) { throw Refused("adapter_contract", why); }
void need(bool holds, const char* why) { if (!holds) refuse(why); }
void hold(bool holds, const char* rule) { if (!holds) throw SpecError(rule); }

std::string digest_of(const Array& items) { return digest(items); }

std::string pair_id(const std::string& a, const std::string& b) { return sha256_hex(std::min(a, b) + ":" + std::max(a, b)); }
Value pair_of(const std::string& a, const std::string& b) { return object({{"id", pair_id(a, b)}, {"members", Array{std::min(a, b), std::max(a, b)}}}); }

size_t quoted_chars(const Value& mention) { return py_len(str(at(mention, "evidence"), "quote")) + py_len(str(at(mention, "context"), "quote")); }

struct Phase {
    const char *role, *revision, *reply, *field;
};
const Phase& phase_of(const std::string& name) {
    static const Phase propose{"proposer_role", "ghimera-identity-propose/1", "IdentityProposal", "identity_proposal"},
        review{"reviewer_role", "ghimera-identity-review/1", "IdentityReview", "identity_review"};
    return name == "identity_propose" ? propose : review;
}
const Value& service_of(const Recipe& recipe, const std::string& phase) { return recipe.service(str(recipe.identity_automation, phase_of(phase).role)); }

void check_call(const Recipe& recipe, const Value& call, const std::string& phase) {
    need(!call.is_null() && str(call, "task") == phase && at(call, "service") == service_of(recipe, phase) && str(call, "prompt_revision") == phase_of(phase).revision && str(call, "outcome") == "success",
         "an identity result needs the successful call of its configured model");
}

void check_request(const Recipe& recipe, const Value& request) {
    const Value& policy = recipe.identity_automation;
    need(!policy.is_null() && str(request, "policy_digest") == digest(policy), "the request is of another policy");
    const auto &mentions = list(request, "mentions"), &pairs = list(request, "pairs");
    size_t chars = 0;
    std::map<std::string, const Value*> by_id;
    for (const auto& m : mentions) chars += quoted_chars(m), by_id[str(m, "node_id")] = &m;
    need(static_cast<long long>(mentions.size()) <= num(policy, "max_mentions") && static_cast<long long>(pairs.size()) <= num(policy, "max_pairs_per_pass") &&
             static_cast<long long>(py_len(wire(request))) <= num(policy, "max_context_chars") && static_cast<long long>(chars) <= num(policy, "max_evidence_chars") &&
             str(request, "history_digest") == digest_of(list(request, "history")),
         "the request exceeds the recipe's limits or its history changed");
    need(by_id.size() == mentions.size(), "a name appears twice");
    for (const auto& m : mentions) {
        const Value &e = at(m, "evidence"), &c = at(m, "context");
        const Chars around(str(c, "quote"));
        need(contains(strings(policy, "roles"), str(m, "role")) && at(e, "quote") == at(m, "surface") && at(e, "document_id") == at(c, "document_id") && at(e, "document_sha256") == at(c, "document_sha256") &&
                 at(e, "text_sha256") == at(c, "text_sha256") && num(c, "start") <= num(e, "start") && num(e, "end") <= num(c, "end") &&
                 around.slice(static_cast<size_t>(num(e, "start") - num(c, "start")), static_cast<size_t>(num(e, "end") - num(c, "start"))) == str(m, "surface"),
             "a name is not in the passage it is shown with");
    }
    std::set<std::string> ids;
    for (const auto& p : pairs) {
        const auto members = strings(p, "members");
        need(by_id.count(members[0]) && by_id.count(members[1]) && p == pair_of(members[0], members[1]) && at(*by_id[members[0]], "role") == at(*by_id[members[1]], "role") && ids.insert(str(p, "id")).second,
             "a pair is not of two names of one role that were given");
    }
}

// Only evidence that was offered counts, and both names have to be in it.
void check_witnesses(const Value& policy, const Value& request, const Value& pair, const Array& evidence, const std::string& reason) {
    Array offered;
    std::vector<const Value*> members;
    for (const auto& m : list(request, "mentions"))
        if (contains(strings(pair, "members"), str(m, "node_id"))) members.push_back(&m), offered.push_back(at(m, "evidence")), offered.push_back(at(m, "context"));
    std::vector<std::string> seen;
    for (const auto& e : evidence) seen.push_back(digest(e));
    need(!py_strip(reason).empty() && static_cast<long long>(py_len(reason)) <= num(policy, "max_reason_chars") && !evidence.empty() && distinct(seen) &&
             std::all_of(evidence.begin(), evidence.end(), [&](const Value& e) { return std::find(offered.begin(), offered.end(), e) != offered.end(); }) &&
             std::all_of(members.begin(), members.end(), [&](const Value* m) {
                 return std::any_of(evidence.begin(), evidence.end(), [&](const Value& e) {
                     return at(e, "document_id") == at(at(*m, "evidence"), "document_id") && str(e, "quote").find(str(*m, "surface")) != std::string::npos;
                 });
             }),
         "an identity answer cites evidence that was not offered, or none for one of the names");
}
void check_dates(const Value& hypothesis, const Array& evidence) {
    for (const char* key : {"valid_from", "valid_to"})
        need(!has(hypothesis, key) || std::any_of(evidence.begin(), evidence.end(), [&](const Value& e) { return str(e, "quote").find(str(hypothesis, key)) != std::string::npos; }),
             "an identity answer gives a date that its evidence does not");
}
void check_reason(const Value& policy, const Value& item) {
    need(!py_strip(str(item, "reason")).empty() && static_cast<long long>(py_len(str(item, "reason"))) <= num(policy, "max_reason_chars"), "an identity answer needs a reason within the limit");
}

std::map<std::string, const Value*> by(const Array& items, const std::string& key) {
    std::map<std::string, const Value*> out;
    for (const auto& item : items) out[str(item, key)] = &item;
    return out;
}
bool same_pairs(const Array& items, const std::map<std::string, const Value*>& pairs) {
    const auto ids = by(items, "pair_id");
    return items.size() == pairs.size() && ids.size() == pairs.size() && std::equal(ids.begin(), ids.end(), pairs.begin(), [](const auto& a, const auto& b) { return a.first == b.first; });
}

void check_hypotheses(const Recipe& recipe, const Value& request, const Value& proposal) {
    check_request(recipe, request);
    check_call(recipe, at(proposal, "model_call"), "identity_propose");
    const auto pairs = by(list(request, "pairs"), "id");
    need(str(proposal, "request_digest") == digest(request) && same_pairs(list(proposal, "hypotheses"), pairs), "the proposal is of another request or leaves out a pair");
    for (const auto& h : list(proposal, "hypotheses")) {
        check_reason(recipe.identity_automation, h);
        if (str(h, "operation") == "unresolved") continue;
        check_witnesses(recipe.identity_automation, request, *pairs.at(str(h, "pair_id")), list(h, "evidence"), str(h, "reason"));
        check_dates(h, list(h, "evidence"));
    }
}

// The result is the very bytes that one logged call returned.
void check_binding(const Recipe& recipe, const Array& rows, size_t before, const std::string& phase, const Value& payload, const Value& result) {
    check_call(recipe, at(result, "model_call"), phase);
    const std::string input = sha256_hex(canonical(object({{"records", Array{payload}}, {"values", Value::object()}}))), body = wire(result);
    const Value *intent = nullptr, *ack = nullptr;
    for (size_t i = 0; i < before; ++i) {
        const Value& asked = at(rows[i], "model_intent");
        if (str(asked, "phase") == phase && str(asked, "input_sha256") == input) {
            hold(!intent, "identity result requires exactly one original matching invocation");
            intent = &rows[i];
        }
    }
    hold(intent && at(*intent, "model") == model_identity(service_of(recipe, phase)), "identity result requires exactly one original matching invocation");
    for (size_t i = 0; i < before; ++i)
        if (const Value& a = at(rows[i], "model_ack"); !a.is_null() && at(a, "intent_sequence") == at(*intent, "sequence")) {
            hold(!ack, "identity result must retain exact original acknowledged output bytes");
            ack = &a;
        }
    hold(ack && str(*ack, "outcome") == "returned" && str(*ack, "output_scope") == "port_output" && has(*ack, "stored_output") &&
             base64_decode(str(at(*ack, "stored_output"), "body_base64")) == body && str(*ack, "output_sha256") == sha256_hex(body),
         "identity result must retain exact original acknowledged output bytes");
}

Value review_payload(const Value& request, const Value& proposal) {
    return record("IdentityReviewRequest", object({{"schema", "ghimera.identity-review-request/1"}, {"request", request}, {"proposal", proposal}}));
}

const Value* proposal_for(const Array& rows, size_t before, const Value& request) {
    for (size_t i = 0; i < before; ++i)
        if (has(rows[i], "identity_proposal") && at(rows[i], "identity_request") == request) return &at(rows[i], "identity_proposal");
    return nullptr;
}

bool starts_with_history(const Array& longer, const Array& shorter) {
    return shorter.size() <= longer.size() && std::equal(shorter.begin(), shorter.end(), longer.begin());
}

}  // namespace

Array acknowledged_history(const Array& rows) {
    Array history;
    for (const auto& row : rows) {
        if (has(row, "identity_history")) history = list(at(row, "identity_history"), "decisions");
        if (const Value& seen = at(row, "identity_observation"); !seen.is_null()) {
            history = list(at(seen, "request"), "history");
            for (const auto& d : list(seen, "decisions")) history.push_back(d);
        }
    }
    return history;
}

Value identity_request(const Recipe& recipe, const std::string& question, const Array& rows, const ResearchGraph& graph) {
    const Value& policy = recipe.identity_automation;
    need(!policy.is_null(), "identity automation is absent");
    Array all;
    std::map<std::string, size_t> place;
    std::map<std::string, Value> asked;  // pairs looked at in earlier passes
    for (const auto& row : rows) {
        for (const auto& p : list(at(at(row, "identity_observation"), "request"), "pairs")) asked[str(p, "id")] = p;
        const Value& window = at(row, "semantic_window");
        if (window.is_null()) continue;
        const Value* page = graph.find(str(window, "graph_document_id"));
        if (!page || !has(*page, "text") || !has(*page, "content_sha256")) throw Refused("graph_contract", "a page that names came from is not in the graph");
        const Value context = text_evidence(str(*page, "id"), str(*page, "content_sha256"), str(*page, "text"), static_cast<size_t>(num(window, "start")), static_cast<size_t>(num(window, "end")), at(*page, "pdf_reading"));
        std::vector<std::string> admitted;
        for (const auto& n : list(window, "nodes")) admitted.push_back(str(n, "id"));
        for (const auto& e : list(window, "entities")) {
            const Value& node = at(e, "node");
            if (!contains(admitted, str(node, "id")) || !contains(strings(policy, "roles"), str(node, "role"))) continue;
            const Value mention = object({{"node_id", at(node, "id")}, {"role", at(node, "role")}, {"surface", at(node, "label")}, {"evidence", at(e, "evidence")}, {"context", context}});
            if (const auto [found, fresh] = place.emplace(str(node, "id"), all.size()); fresh) all.push_back(mention);
            else all[found->second] = mention;
        }
    }
    const auto role = [&](const std::string& id) { return str(all[place.at(id)], "role"); };
    std::map<std::string, long long> counts, degree;
    for (const auto& m : all) ++counts[str(m, "role")];
    long long possible = 0;
    for (const auto& [name, n] : counts) possible += n * (n - 1) / 2;
    for (const auto& [id, p] : asked) {
        const auto m = strings(p, "members");
        if (place.count(m[0]) && place.count(m[1]) && role(m[0]) == role(m[1])) --possible, ++degree[m[0]], ++degree[m[1]];
    }
    const auto open = [&](const Value& a, const Value& b) { return !asked.count(pair_id(str(a, "node_id"), str(b, "node_id"))); };
    Array chosen;
    size_t chars = 0;
    // One role a pass, the newest names first; names whose pairs are all done make room for older ones.
    for (auto m = all.rbegin(); m != all.rend(); ++m) {
        if (degree[str(*m, "node_id")] >= counts[str(*m, "role")] - 1) continue;
        if (!chosen.empty() && (!(at(*m, "role") == at(chosen[0], "role")) || std::none_of(chosen.begin(), chosen.end(), [&](const Value& c) { return open(*m, c); }))) continue;
        const size_t cost = quoted_chars(*m);
        if (static_cast<long long>(chosen.size()) < num(policy, "max_mentions") && static_cast<long long>(chars + cost) <= num(policy, "max_evidence_chars")) chosen.push_back(*m), chars += cost;
    }
    for (;;) {
        Array pairs;
        for (size_t i = 0; i < chosen.size(); ++i)
            for (size_t j = i + 1; j < chosen.size(); ++j)
                if (at(chosen[i], "role") == at(chosen[j], "role") && open(chosen[i], chosen[j])) pairs.push_back(pair_of(str(chosen[i], "node_id"), str(chosen[j], "node_id")));
        if (static_cast<long long>(pairs.size()) > num(policy, "max_pairs_per_pass")) pairs.resize(static_cast<size_t>(num(policy, "max_pairs_per_pass")));
        const Value request = record("IdentityRequest", object({{"schema", "ghimera.identity-proposal-request/1"}, {"intent", question}, {"run_id", graph.run_id()}, {"policy_digest", digest(policy)},
            {"population_digest", digest_of(all)}, {"history_digest", digest_of(graph.decisions())}, {"history", graph.decisions()}, {"checkpoint", graph.checkpoint()}, {"mentions", chosen},
            {"pairs", pairs}, {"omitted_mentions", all.size() - chosen.size()}, {"omitted_pairs", possible - static_cast<long long>(pairs.size())}}));
        if (const size_t size = py_len(wire(request)); static_cast<long long>(size) <= num(policy, "max_context_chars")) return request;
        else if (chosen.empty()) throw Refused("bound_exceeded", "no pair fits identity_automation.max_context_chars (" + std::to_string(size) + " characters)");
        chosen.pop_back();
    }
}

Array identity_decisions(const Recipe& recipe, const Value& request, const Value& proposal, const Value& review) {
    check_hypotheses(recipe, request, proposal);
    check_call(recipe, at(review, "model_call"), "identity_review");
    const auto pairs = by(list(request, "pairs"), "id"), hypotheses = by(list(proposal, "hypotheses"), "pair_id");
    need(str(review, "proposal_digest") == digest(proposal) && same_pairs(list(review, "assessments"), pairs), "the review is of another proposal or leaves out a pair");
    Array out;
    for (const auto& a : list(review, "assessments")) {
        const Value& h = *hypotheses.at(str(a, "pair_id"));
        check_reason(recipe.identity_automation, a);
        if (str(h, "operation") == "unresolved" || str(a, "identity") != "supported" || str(a, "role_compatibility") != "supported" || str(a, "temporal") != "supported") continue;
        const Value& pair = *pairs.at(str(a, "pair_id"));
        check_witnesses(recipe.identity_automation, request, pair, list(a, "evidence"), str(a, "reason"));
        check_dates(h, list(a, "evidence"));
        out.push_back(sealed("ModelDecision", "resolution", object({{"id", {}}, {"schema", "ghimera.identity-decision/2"}, {"operation", at(h, "operation")}, {"members", at(pair, "members")}, {"retracts", Value::array()},
            {"evidence", at(a, "evidence")}, {"authority", at(at(at(review, "model_call"), "service"), "model_id")}, {"revision", phase_of("identity_review").revision}, {"reason", at(a, "reason")},
            {"basis", "model_reviewed"}, {"valid_from", at(h, "valid_from")}, {"valid_to", at(h, "valid_to")}, {"population_digest", at(request, "population_digest")}, {"proposal_digest", digest(proposal)},
            {"review_digest", digest(review)}, {"proposal_call", at(proposal, "model_call")}, {"review_call", at(review, "model_call")}})));
    }
    return out;
}

ResearchGraph::Proof identity_proof(const Recipe& recipe, const RunLog& log) {
    return [&recipe, &log](const Array& added, const Value& checkpoint, const Array& history) {
        const auto& rows = log.rows();
        for (size_t i = rows.size(); i-- > 0;) {
            const Value &request = at(rows[i], "identity_request"), &review = at(rows[i], "identity_review");
            if (request.is_null() || review.is_null() || !(at(request, "checkpoint") == checkpoint) || !(list(request, "history") == history)) continue;
            const Value* proposal = proposal_for(rows, i, request);
            if (!proposal) continue;
            check_binding(recipe, rows, i, "identity_propose", request, *proposal);
            check_binding(recipe, rows, i, "identity_review", review_payload(request, *proposal), review);
            if (identity_decisions(recipe, request, *proposal, review) == added) return;
        }
        throw SpecError("model decisions require exact prior native proposal/review and graph checkpoint");
    };
}

IdentityStage::IdentityStage(const Recipe& recipe, AiModel& proposer, AiModel& reviewer) : recipe_(recipe), proposer_(proposer), reviewer_(reviewer) {
    if (recipe.identity_automation.is_null()) throw SpecError("identity stage requires its exact effective policy");
}

Value IdentityStage::call(RunLog& log, const Value& request, const std::string& phase, AiModel& model, const Value& payload, const std::function<void(const Value&)>& check) {
    const Phase& about = phase_of(phase);
    const Value& service = service_of(recipe_, phase);
    const std::string input = sha256_hex(canonical(object({{"records", Array{payload}}, {"values", Value::object()}})));
    // A call that was made before is not made again: its answer is read from the log.
    for (const auto& row : log.rows())
        if (str(row, "event") == phase && at(row, "identity_request") == request) {
            if (has(row, "refusal")) throw Refused(str(row, "refusal"), "this identity call was refused before");
            check_binding(recipe_, log.rows(), log.rows().size(), phase, payload, at(row, about.field));
            return at(row, about.field);
        }
    // Nor one that was made and never answered.
    const Value *asked = nullptr, *answer = nullptr;
    for (const auto& row : log.rows()) {
        if (str(at(row, "model_intent"), "phase") == phase && str(at(row, "model_intent"), "input_sha256") == input) asked = &row;
        if (asked && has(row, "model_ack") && at(at(row, "model_ack"), "intent_sequence") == at(*asked, "sequence")) answer = &row;
    }
    const bool lost = asked && !(answer && str(at(*answer, "model_ack"), "outcome") == "returned");
    Value row = object({{"model", model_identity(service)}, {"identity_request", request}});
    const auto refused = [&](const AiError& e, const Value& evidence) {
        row.set("model_call", evidence), row.set("refusal", e.code), row.set("reason", "identity_call_refused_or_cancelled");
        log.add(phase, row);
    };
    Value result;
    try {
        if (lost) refuse("this identity call's outcome is unknown; it is not made twice");
        result = record(about.reply, logged_call(recipe_, log, phase, service, {}, {payload}, Value::object(), [&] {
            return record(about.reply, ask(model, recipe_.model(str(recipe_.identity_automation, about.role)), identity_job(recipe_, payload)));
        }));
        check(result);
    } catch (const CallRefused& e) {
        refused(e, e.evidence);
        throw;
    } catch (const AiError& e) {
        refused(e, at(result, "model_call"));
        throw;
    }
    row.set("model_call", at(result, "model_call")), row.set(about.field, result), row.set("reason", "identity_model_return_observed");
    log.add(phase, row);
    return result;
}

void IdentityStage::run(const std::string& question, ResearchGraph& graph, RunLog& log) {
    const Value& policy = recipe_.identity_automation;
    check_identity_rows(recipe_, log.rows(), &graph);
    std::set<long long> waiting;
    for (const auto& row : log.rows()) {
        if (const auto& phase = str(at(row, "model_intent"), "phase"); phase == "identity_propose" || phase == "identity_review") waiting.insert(num(row, "sequence"));
        if (const Value& ack = at(row, "model_ack"); !ack.is_null() && (str(ack, "outcome") == "returned" || has(ack, "refused_call"))) waiting.erase(num(ack, "intent_sequence"));
    }
    need(waiting.empty(), "an earlier identity call has an unknown outcome; settle it first");
    if (!(graph.decisions() == acknowledged_history(log.rows())))
        log.add("identity_history", object({{"reason", "native_reversible_graph_history_observed"}, {"identity_history", object({{"schema", "ghimera.identity-history/1"}, {"run_id", graph.run_id()},
            {"policy_digest", digest(policy)}, {"graph_config_digest", graph.config_digest()}, {"checkpoint", graph.checkpoint()}, {"decisions", graph.decisions()}})}}));
    const Value request = identity_request(recipe_, question, log.rows(), graph);
    if (list(request, "pairs").empty()) return;
    const Value proposal = call(log, request, "identity_propose", proposer_, request, [&](const Value& p) { check_hypotheses(recipe_, request, p); });
    const Value payload = review_payload(request, proposal);
    if (const size_t size = py_len(wire(payload)); static_cast<long long>(size) > num(policy, "max_context_chars"))
        throw Refused("bound_exceeded", "the review request has " + std::to_string(size) + " characters, over identity_automation.max_context_chars");
    const Value review = call(log, request, "identity_review", reviewer_, payload, [&](const Value& r) { identity_decisions(recipe_, request, proposal, r); });
    const Array decisions = identity_decisions(recipe_, request, proposal, review);
    if (!(graph.checkpoint() == at(request, "checkpoint")) || !(graph.decisions() == list(request, "history"))) throw Refused("graph_contract", "the graph changed while the names were being checked");
    graph.append({}, {}, decisions);
    log.add("identity_resolution", object({{"reason", "reviewed_identity_graph_acknowledged"}, {"identity_observation", object({{"schema", "ghimera.identity-observation/1"}, {"request", request}, {"proposal", proposal},
        {"review", review}, {"decisions", decisions}, {"checkpoint", graph.checkpoint()}, {"withheld_pairs", list(request, "pairs").size() - decisions.size()}})}}));
}

void check_identity_rows(const Recipe& recipe, const Array& rows, const ResearchGraph* graph) {
    const Value& policy = recipe.identity_automation;
    std::map<std::string, std::pair<const Value*, const Value*>> named;  // each name's entity, and the passage it came from
    Array history;
    const auto by_model = [](const Value& d) { return str(d, "basis") == "model_reviewed"; };
    const auto known = [&](const Value& d) { return std::find(history.begin(), history.end(), d) != history.end(); };
    for (size_t i = 0; i < rows.size(); ++i) {
        const Value& row = rows[i];
        const auto& phase = str(at(row, "model_intent"), "phase");
        const Value &past = at(row, "identity_history"), &seen = at(row, "identity_observation");
        const Value& request = has(row, "identity_request") ? at(row, "identity_request") : at(seen, "request");
        hold(!policy.is_null() || ((phase != "identity_propose" && phase != "identity_review") && past.is_null() && request.is_null()), "identity observations require their original opt-in policy");
        if (!past.is_null()) {
            const auto& all = list(past, "decisions");
            hold(str(past, "policy_digest") == digest(policy) && str(past, "graph_config_digest") == digest(recipe.graph) && starts_with_history(all, history) &&
                     std::all_of(all.begin(), all.end(), [&](const Value& d) { return !by_model(d) || known(d); }),
                 "identity history may observe native manual additions, never adopt model effects");
            hold(!graph || (str(past, "run_id") == graph->run_id() && starts_with_history(graph->decisions(), all) && has(past, "checkpoint") && !graph->checkpoint().is_null() &&
                            (num(at(past, "checkpoint"), "sequence") < num(graph->checkpoint(), "sequence") || at(past, "checkpoint") == graph->checkpoint())),
                 "identity history must bind the original native graph checkpoint");
        }
        if (!request.is_null()) {
            check_request(recipe, request);
            hold(starts_with_history(list(request, "history"), history), "identity requests cannot erase reversible acknowledged history");
            for (const auto& m : list(request, "mentions")) {
                const auto found = named.find(str(m, "node_id"));
                hold(found != named.end() && found->second.second, "identity proposal must bind earlier acknowledged source-local mentions");
                const auto& [entity, window] = found->second;
                const Value& context = at(m, "context");
                hold(at(m, "surface") == at(at(*entity, "node"), "label") && at(m, "role") == at(at(*entity, "node"), "role") && at(m, "evidence") == at(*entity, "evidence"),
                     "identity proposal must bind earlier acknowledged source-local mentions");
                hold(at(context, "document_id") == at(*window, "graph_document_id") && at(context, "start") == at(*window, "start") && at(context, "end") == at(*window, "end") &&
                         at(context, "document_sha256") == at(*window, "document_sha256") && at(context, "text_sha256") == at(*window, "text_sha256"),
                     "identity context must be the exact previously admitted native window");
                if (!graph) continue;
                const Value* page = graph->find(str(context, "document_id"));
                hold(page && evidence_matches(context, *page), "identity context must preserve exact native graph text bytes");
            }
        }
        if (const Value& proposal = at(row, "identity_proposal"); !proposal.is_null()) {
            check_hypotheses(recipe, request, proposal);
            check_binding(recipe, rows, i, "identity_propose", request, proposal);
        }
        if (const Value& review = at(row, "identity_review"); !review.is_null()) {
            const Value* proposal = proposal_for(rows, i, request);
            hold(proposal, "identity review cannot precede its original proposal");
            check_binding(recipe, rows, i, "identity_review", review_payload(request, *proposal), review);
        }
        if (!seen.is_null()) {
            const Array expected = identity_decisions(recipe, request, at(seen, "proposal"), at(seen, "review"));
            hold(list(seen, "decisions") == expected && num(seen, "withheld_pairs") == static_cast<long long>(list(request, "pairs").size() - expected.size()),
                 "identity decisions must derive exactly from separate reviewed proposals");
            const auto observed = [&](const char* field, const char* mine) {
                return std::any_of(rows.begin(), rows.begin() + static_cast<long>(i), [&](const Value& r) { return at(r, field) == at(seen, mine) && at(r, "identity_request") == request; });
            };
            hold(observed("identity_proposal", "proposal") && observed("identity_review", "review"), "identity graph acknowledgement requires preceding actual proposal and review observations");
            Value checkpoint = at(request, "checkpoint");
            if (!expected.empty()) {
                const Value batch = record("Batch", object({{"schema", "chimera.graph-batch/1"}, {"run_id", at(request, "run_id")}, {"config_digest", digest(recipe.graph)},
                    {"sequence", checkpoint.is_null() ? 0 : num(checkpoint, "sequence") + 1}, {"previous_digest", at(checkpoint, "digest")}, {"nodes", Value::array()}, {"edges", Value::array()}, {"identity_decisions", expected}}));
                checkpoint = object({{"sequence", at(batch, "sequence")}, {"digest", digest(batch)}});
            }
            hold(at(seen, "checkpoint") == checkpoint, "identity observation must preserve the exact graph batch acknowledgement");
            hold(!graph || std::all_of(expected.begin(), expected.end(), [&](const Value& d) { return std::find(graph->decisions().begin(), graph->decisions().end(), d) != graph->decisions().end(); }),
                 "identity decisions must be retained in the original graph history");
        }
        if (!past.is_null() || !seen.is_null()) history = acknowledged_history({row});
        const Value& window = at(row, "semantic_window");
        for (const auto& e : list(window, "entities"))
            if (const auto& nodes = list(window, "nodes"); std::find(nodes.begin(), nodes.end(), at(e, "node")) != nodes.end())
                if (auto& [entity, from] = named[str(at(e, "node"), "id")]; true) from = !entity || from == &window ? &window : nullptr, entity = &e;
    }
    hold(!graph || std::all_of(graph->decisions().begin(), graph->decisions().end(), [&](const Value& d) { return !by_model(d) || known(d); }), "unacknowledged identity graph effects remain held");
}

}  // namespace ghn::graph
