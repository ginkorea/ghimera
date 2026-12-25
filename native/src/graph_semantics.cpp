// Names and stated relations from a page, tied to its exact words: the requests, the checks on the replies, the
// second AI's review, and what of it goes into the graph.
#include <algorithm>
#include <cmath>
#include <map>
#include <set>

#include "ai_texts.hpp"
#include "chars.hpp"
#include "graph_jobs.hpp"
#include "record_json.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn::graph {
namespace {

[[noreturn]] void refuse(const std::string& why) { throw Refused("semantic_extraction_failed", why); }
void need(bool holds, const char* why) { if (!holds) refuse(why); }

Value without(Value v, const std::string& key) {
    v.erase(key);
    return v;
}

// Where `words` stand in `text`, in characters, none overlapping the one before.
std::vector<size_t> occurrences(const std::string& text, const std::string& words) {
    std::vector<size_t> out;
    size_t byte = 0, character = 0;
    for (size_t found; (found = text.find(words, byte)) != std::string::npos; byte = found + words.size()) {
        character += py_len(text.substr(byte, found - byte));
        out.push_back(character);
        character += py_len(words);
    }
    return out;
}

std::string verdict(std::initializer_list<const Value*> checks) {
    std::string out = "supported";
    for (const Value* c : checks) {
        if (str(*c, "verdict") == "unsupported") return "unsupported";
        if (str(*c, "verdict") == "ambiguous") out = "ambiguous";
    }
    return out;
}

const Value& verification(const Recipe& recipe) { return at(recipe.semantics, "verification"); }
char version(const Value& config) { return str(config, "schema").back(); }
const ai::ModelService& extractor_service(const Recipe& recipe) { return recipe.model(str(recipe.semantics, "model_role")); }
const ai::ModelService& review_service(const Recipe& recipe) { return recipe.model(str(verification(recipe), "model_role")); }
bool quoted(const std::string& profile) { return profile == "native_quote_checks" || profile == "compact_native_quote_checks"; }

std::string prompt_of(const char* task, const Recipe& recipe) {
    return ai::prompt_revision({task, "", {}, object({{"semantic_recipe", recipe.semantics}})}, false);
}
std::string review_reply(const Value& check, bool part) {
    const auto& profile = str(check, "prompt_profile");
    if (part) return quoted(profile) ? "NativeQuotedSemanticReview" : profile == "independent_dimension_checks" ? "IndependentSemanticReview" : "GroundedSemanticReview";
    return version(check) == '3' ? "GroundedSemanticReview" : version(check) == '2' ? "FactorizedSemanticReview" : "SemanticReview";
}

// The one passage a job is about, and nothing chosen beside it.
ai::EvidenceContext passage_context(const GraphDocument& document, size_t start, size_t end) {
    const Value citation = window_citation(document, start, end);
    const size_t total = py_len(document.text);
    Value about = object({{"document_id", at(citation, "document_id")}, {"url", document.url}, {"title", document.title}, {"language", document.language},
                          {"text_chars", total}, {"selected_chars", end - start}, {"omitted_chars", total - (end - start)}});
    size_t shown = 0, words = 0;
    for (const auto& reading : image_readings(document.images)) {
        shown += py_len(str(reading, "text"));
        for (const auto& span : list(reading, "spans")) words += py_len(str(span, "quote"));
    }
    if (shown) about.set("visual_chars", shown);
    if (words) about.set("omitted_visual_chars", words);
    return {{{citation_id(citation), citation}}, Array{about}};
}

}  // namespace

Value window_citation(const GraphDocument& document, size_t start, size_t end) {
    const Value evidence = text_evidence("doc:" + document.sha256, document.sha256, document.text, start, end, document.pdf_reading);
    Value out = object({{"document_id", at(evidence, "document_id")}, {"source_url", document.url}});
    for (const char* key : {"document_sha256", "text_sha256", "start", "end", "quote", "basis", "page_indices"})
        if (has(evidence, key)) out.set(key, at(evidence, key));
    return record("Citation", out, "citation");
}
std::string citation_id(const Value& citation) { return "cite:" + digest(citation); }

Value graph_contract(const Recipe& recipe) {
    if (version(recipe.semantics) < '5') return {};
    const auto pick = [&](const char* from, const std::string& name) {
        for (const auto& item : list(recipe.graph, from))
            if (str(item, "name") == name) return item;
        return Value();
    };
    Array roles, relations;
    for (const auto& name : strings(recipe.semantics, "entity_roles")) roles.push_back(pick("roles", name));
    for (const auto& name : strings(recipe.semantics, "relation_rules")) relations.push_back(pick("relations", name));
    return record("Contract", object({{"schema", "ghimera.semantic-graph-contract/1"}, {"graph_config_sha256", digest(recipe.graph)}, {"semantic_policy_sha256", digest(recipe.semantics)},
        {"roles", roles}, {"mention_rule", pick("relations", str(recipe.semantics, "mention_rule"))}, {"relations", relations}}));
}

ModelJob extraction_job(const Recipe& recipe, const std::string& question, const GraphDocument& document, size_t start, size_t end) {
    ModelJob job{{"semantic_extract", question, passage_context(document, start, end)}, "SemanticProposal", ai::reply_schema("SemanticProposal")};
    job.prompt.more.set("semantic_recipe", recipe.semantics);
    if (const Value contract = graph_contract(recipe); !contract.is_null()) job.prompt.more.set("semantic_graph_contract", contract);
    return job;
}

// ── the second AI's request ─────────────────────────────────────────────────
Array quote_templates(const std::string& quote, const std::string& citation) {
    // The whole passage, then its clauses with every character kept.
    static const std::set<uint32_t> stops = {0x3002, 0xFF01, 0xFF1F, '.', '!', '?', '\n'};
    const auto letters = utf8_decode(quote);
    const Chars chars(quote);
    std::vector<std::pair<size_t, size_t>> spans{{0, letters.size()}};
    size_t start = 0;
    const auto take = [&](size_t end) {
        if (!py_strip(chars.slice(start, end)).empty() && std::find(spans.begin(), spans.end(), std::pair(start, end)) == spans.end()) spans.emplace_back(start, end);
        start = end;
    };
    for (size_t i = 0; i < letters.size(); ++i)
        if (stops.count(letters[i]) && (i + 1 == letters.size() || !stops.count(letters[i + 1]))) take(i + 1);
    if (start < letters.size()) take(letters.size());
    Array out;
    for (const auto& [from, to] : spans) {
        const std::string text = chars.slice(from, to);
        const auto places = occurrences(quote, text);
        const auto place = std::find(places.begin(), places.end(), from);
        need(place != places.end(), "a clause of the passage has no place of its own");
        out.push_back(record("QuoteTemplate", object({{"quote_id", sha256_hex(json::dump(Array{"ghimera.native-quote/1", citation, from, to, text}))}, {"citation_id", citation},
            {"start", from}, {"end", to}, {"quote", text}, {"occurrence", place - places.begin()}})));
    }
    return out;
}

Array review_selections(const Value& check, const Value& proposal) {
    Array out;
    const auto part = [&](Array keys, Array indices, bool coverage) {
        out.push_back(record("ReviewSelection", object({{"schema", "ghimera.review-selection/1"}, {"mention_keys", std::move(keys)}, {"relation_indices", std::move(indices)}, {"coverage", coverage}})));
    };
    const auto &mentions = list(proposal, "mentions"), &relations = list(proposal, "relations");
    const auto split = [&](size_t count, long long at_once, const auto& item, bool names) {
        for (size_t i = 0; i < count; i += static_cast<size_t>(at_once)) {
            Array chosen;
            for (size_t j = i; j < std::min(count, i + static_cast<size_t>(at_once)); ++j) chosen.push_back(item(j));
            names ? part(chosen, {}, false) : part({}, chosen, false);
        }
    };
    split(mentions.size(), num(check, "max_mentions_per_call"), [&](size_t i) { return at(mentions[i], "key"); }, true);
    split(relations.size(), num(check, "max_relations_per_call"), [](size_t i) { return Value(i); }, false);
    part({}, {}, true);
    return out;
}

ModelJob review_job(const Recipe& recipe, const std::string& question, const GraphDocument& document, size_t start, size_t end, const Value& proposal, const Value& selection) {
    const Value& check = verification(recipe);
    const auto& profile = str(check, "prompt_profile");
    const bool part = !selection.is_null(), compact = profile == "compact_native_quote_checks";
    ModelJob job{{"semantic_review", question, passage_context(document, start, end)}, review_reply(check, part), {}};
    auto& more = job.prompt.more;
    more.set("semantic_recipe", recipe.semantics);
    more.set("semantic_proposal", proposal);
    std::vector<std::string> ids;
    if (part) more.set("semantic_review_selection", selection);
    if (quoted(profile) && (!compact || at(selection, "coverage").as_bool())) {
        const auto& window = job.prompt.evidence.windows[0];
        const Array templates = quote_templates(str(window.citation, "quote"), window.id);
        Array choices;
        for (const auto& t : templates) {
            ids.push_back(str(t, "quote_id"));
            choices.push_back(object({{"quote_id", at(t, "quote_id")}, {"quote", at(t, "quote")}}));
        }
        more.set(compact ? "native_quote_choices" : "native_quote_templates", compact ? choices : templates);
    }
    more.set("proposal_digest", digest(proposal));
    const bool dates = quoted(profile) || profile == "independent_dimension_checks" || profile == "proposal_date_checks";
    job.schema = ai::reply_schema(job.reply);
    if (part) job.schema = ai::review_part_schema(job.schema, selection, num(check, "max_coverage_findings"), dates ? &proposal : nullptr, ids);
    return job;
}

Value finish_review(const Recipe& recipe, const GraphDocument& document, size_t start, size_t end, const Value& selection, const Value& reply) {
    const auto& profile = str(verification(recipe), "prompt_profile");
    if (selection.is_null() || (!quoted(profile) && profile != "independent_dimension_checks")) return reply;
    Array mentions, relations, findings = list(reply, "coverage_findings");
    for (const auto& m : list(reply, "mentions")) {
        const Value& c = at(m, "checks");
        mentions.push_back(object({{"key", at(m, "key")}, {"verdict", verdict({&at(c, "named_entity"), &at(c, "role")})}, {"reason", at(m, "reason")}, {"checks", c}}));
    }
    for (const auto& r : list(reply, "relations")) {
        const Value &c = at(r, "checks"), &dates = at(at(c, "validity"), "assessment");
        relations.push_back(object({{"index", at(r, "index")}, {"verdict", dates.is_null() ? verdict({&at(c, "entailment"), &at(c, "direction")}) : verdict({&at(c, "entailment"), &at(c, "direction"), &dates})},
                                    {"reason", at(r, "reason")}, {"checks", c}}));
    }
    Value out = object({{"schema", "ghimera.semantic-review/3"}, {"model_call", at(reply, "model_call")}});
    for (const char* key : {"proposal_digest", "coverage", "coverage_reason"}) out.set(key, at(reply, key));
    const Value answered = with(reply, "model_call", {});
    if (quoted(profile)) {
        const Value window = window_citation(document, start, end);
        const Array templates = quote_templates(str(window, "quote"), citation_id(window));
        for (auto& finding : findings) {
            if (str(finding, "kind") == "mention") continue;
            const auto& id = str(at(finding, "evidence"), "quote_id");
            const auto chosen = std::find_if(templates.begin(), templates.end(), [&](const Value& t) { return str(t, "quote_id") == id; });
            need(chosen != templates.end(), "the review names a quote that was not offered");
            finding.set("evidence", object({{"surface", at(*chosen, "quote")}, {"citation_id", at(*chosen, "citation_id")}, {"occurrence", at(*chosen, "occurrence")}}));
        }
        out.set("quote_response", object({{"response", answered}, {"templates", templates}}));
    } else out.set("dimension_response", answered);
    out.set("mentions", mentions);
    out.set("relations", relations);
    out.set("coverage_findings", findings);
    return record("GroundedSemanticReview", out, "review");
}

Value assemble_review(const Value& proposal, const Array& parts) {
    Array mentions, relations;
    for (const auto& part : parts) {
        for (const auto& m : list(at(part, "review"), "mentions")) mentions.push_back(m);
        for (const auto& r : list(at(part, "review"), "relations")) relations.push_back(r);
    }
    if (mentions.size() != list(proposal, "mentions").size() || relations.size() != list(proposal, "relations").size())
        throw SpecError("review assembly cannot omit original proposed assessments");
    const Value& last = at(parts.back(), "review");
    Value out = object({{"proposal_digest", digest(proposal)}, {"mentions", mentions}, {"relations", relations}, {"schema", "ghimera.semantic-review/4"}, {"parts", parts}});
    for (const char* key : {"coverage", "coverage_reason", "coverage_findings", "model_call"}) out.set(key, at(last, key));
    return record("BatchedSemanticReview", out, "review");
}

// ── checks ──────────────────────────────────────────────────────────────────
void check_findings(const Value& semantics, const Array& findings, const std::string& quote, const std::string& citation, const Value& proposal) {
    const Value& check = at(semantics, "verification");
    need(has(check, "max_coverage_findings") && static_cast<long long>(findings.size()) <= num(check, "max_coverage_findings"), "more missed items than semantics.verification.max_coverage_findings");
    const auto place = [&](const Value& witness) {
        const auto found = occurrences(quote, str(witness, "surface"));
        const auto nth = static_cast<size_t>(num(witness, "occurrence"));
        need(str(witness, "citation_id") == citation && nth < found.size(), "a missed item's words are not in the passage");
        return std::pair(found[nth], found[nth] + py_len(str(witness, "surface")));
    };
    using Key = std::vector<std::string>;
    const auto named = [](const Value& w) { return str(w, "surface") + "\n" + std::to_string(num(w, "occurrence")); };
    std::set<Key> known;
    std::map<std::string, const Value*> by_key;
    for (const auto& m : list(proposal, "mentions")) known.insert({str(m, "role"), named(m)}), by_key[str(m, "key")] = &m;
    for (const auto& r : list(proposal, "relations")) known.insert({str(r, "rule"), named(*by_key.at(str(r, "source"))), named(*by_key.at(str(r, "target")))});
    for (const auto& f : findings) {
        if (str(f, "kind") == "mention") {
            place(f);
            need(contains(strings(semantics, "entity_roles"), str(f, "role")) && known.insert({str(f, "role"), named(f)}).second, "a missed name has an unknown role or was proposed already");
            continue;
        }
        const auto from = place(at(f, "source")), to = place(at(f, "target")), whole = place(at(f, "evidence"));
        need(contains(strings(semantics, "relation_rules"), str(f, "rule")) && known.insert({str(f, "rule"), named(at(f, "source")), named(at(f, "target"))}).second,
             "a missed relation has an unknown rule or was proposed already");
        need(whole.first <= std::min(from.first, to.first) && std::max(from.second, to.second) <= whole.second, "a missed relation's quote does not hold both names");
    }
}

namespace {

void check_call(const Value& call, const ai::ModelService& service, const char* task, const std::string& revision, const GraphDocument& document, size_t start, size_t end, const std::string& window) {
    std::vector<std::string> failed;
    const auto need = [&](bool holds, const char* what) { if (!holds) failed.push_back(what); };
    need(at(call, "service") == service.record, "model call is not this recipe's service");
    need(str(call, "task") == task, "model call is of another task");
    need(str(call, "prompt_revision") == revision, "prompt revision differs from the recipe");
    need(str(call, "outcome") == "success", "model call did not succeed");
    if (failed.empty()) {
        const Array one{Array{"doc:" + document.sha256, start, end}};
        need(str(call, "context_sha256") == ai::record_digest(passage_context(document, start, end).json()) && list(call, "selected_spans") == one &&
                 num(call, "omitted_chars") == static_cast<long long>(py_len(document.text) - (end - start)),
             "model call does not bind the exact window context sent");
    }
    if (!failed.empty()) refuse(window + join(failed, "; "));
}
std::string window_name(size_t start, size_t end) { return "window " + std::to_string(start) + "-" + std::to_string(end) + ": "; }

bool profile_matches(const Value& check, const Value& review) {
    const auto& schema = str(review, "schema");
    const auto& profile = str(check, "prompt_profile");
    if (schema.empty()) return version(check) == '1';
    if (schema.back() == '2') return version(check) == '2';
    if (schema.back() == '4') return version(check) == '4';
    return version(check) >= '3' && quoted(profile) == has(review, "quote_response") && (profile == "independent_dimension_checks") == has(review, "dimension_response");
}

}  // namespace

void check_proposal(const Recipe& recipe, const Value& proposal, const GraphDocument& document, size_t start, size_t end) {
    const Value& policy = recipe.semantics;
    const std::string window = window_name(start, end);
    const size_t total = py_len(document.text), mentions = list(proposal, "mentions").size(), relations = list(proposal, "relations").size();
    if (static_cast<long long>(mentions) > num(policy, "max_mentions_per_window"))
        refuse(window + std::to_string(mentions) + " mentions over max_mentions_per_window=" + std::to_string(num(policy, "max_mentions_per_window")));
    if (static_cast<long long>(relations) > num(policy, "max_relations_per_window"))
        refuse(window + std::to_string(relations) + " relations over max_relations_per_window=" + std::to_string(num(policy, "max_relations_per_window")));
    if (start >= end || end > total) refuse(window + "window outside the " + std::to_string(total) + "-char page");
    if (static_cast<long long>(end - start) > num(policy, "window_chars")) refuse(window + "window of " + std::to_string(end - start) + " chars over window_chars=" + std::to_string(num(policy, "window_chars")));
    check_call(at(proposal, "model_call"), extractor_service(recipe), "semantic_extract", prompt_of("semantic_extract", recipe), document, start, end, window);
}

void check_review(const Recipe& recipe, const Value& proposal, const Value& review, const GraphDocument& document, size_t start, size_t end, const Value& selection) {
    const Value& check = verification(recipe);
    const bool part = !selection.is_null(), batched = str(review, "schema") == "ghimera.semantic-review/4";
    std::set<std::string> keys, judged;
    std::set<long long> indices, weighed;
    if (part) {
        for (const auto& k : strings(selection, "mention_keys")) keys.insert(k);
        for (const auto& i : list(selection, "relation_indices")) indices.insert(i.as_int());
        std::vector<std::string> all;
        for (const auto& m : list(proposal, "mentions")) all.push_back(str(m, "key"));
        need(version(check) == '4' && static_cast<long long>(keys.size()) <= num(check, "max_mentions_per_call") && static_cast<long long>(indices.size()) <= num(check, "max_relations_per_call") &&
                 subset({keys.begin(), keys.end()}, all) && (indices.empty() || *indices.rbegin() < static_cast<long long>(list(proposal, "relations").size())),
             "a review part goes beyond the proposal or the recipe");
        try {
            record("ReviewPart", object({{"selection", selection}, {"review", review}}), "review part");
        } catch (const SpecError& e) {
            refuse(e.what());
        }
    } else {
        for (const auto& m : list(proposal, "mentions")) keys.insert(str(m, "key"));
        for (size_t i = 0; i < list(proposal, "relations").size(); ++i) indices.insert(static_cast<long long>(i));
        need(batched == (version(check) == '4'), "the review is not of the recipe's version");
    }
    for (const auto& m : list(review, "mentions")) judged.insert(str(m, "key"));
    for (const auto& r : list(review, "relations")) weighed.insert(num(r, "index"));
    check_call(at(review, "model_call"), review_service(recipe), "semantic_review", prompt_of("semantic_review", recipe), document, start, end, window_name(start, end));
    need(profile_matches(check, review) && str(review, "proposal_digest") == digest(proposal), "the review is of another proposal or profile");
    need(judged == keys && weighed == indices, "the review leaves out, or adds, names or relations");
    if (str(review, "schema") == "ghimera.semantic-review/3") {
        const Value window = window_citation(document, start, end);
        const auto& quote = str(window, "quote");
        if (const Value& chosen = at(review, "quote_response"); !chosen.is_null()) need(list(chosen, "templates") == quote_templates(quote, citation_id(window)), "the offered quotes changed");
        for (const auto& r : list(review, "relations")) {
            const Value& original = list(proposal, "relations")[static_cast<size_t>(num(r, "index"))];
            need(at(at(at(r, "checks"), "validity"), "asserted").as_bool() == (has(original, "valid_from") || has(original, "valid_to")), "the review says otherwise than the proposal whether a relation has dates");
        }
        check_findings(recipe.semantics, list(review, "coverage_findings"), quote, citation_id(window), proposal);
    }
    if (!batched) return;
    Array chosen;
    for (const auto& p : list(review, "parts")) chosen.push_back(at(p, "selection"));
    need(chosen == review_selections(check, proposal), "the review's parts are not the recipe's");
    for (const auto& p : list(review, "parts")) check_review(recipe, proposal, at(p, "review"), document, start, end, at(p, "selection"));
}

// ── what goes into the graph ────────────────────────────────────────────────
namespace {

void check_attempt(const Value& selection, const Value& ref, size_t index, size_t start, size_t end, long long omitted) {
    const auto& windows = list(at(selection, "context"), "windows");
    if (ref.is_null() || str(ref, "selection_sha256") != digest(selection) || num(ref, "window_index") != static_cast<long long>(index) || index >= windows.size())
        throw SpecError("semantic attempt must bind the next exact selected original window");
    if (num(windows[index], "start") != static_cast<long long>(start) || num(windows[index], "end") != static_cast<long long>(end) ||
        omitted != (index + 1 == windows.size() ? num(at(selection, "context"), "omitted_chars") : 0))
        throw SpecError("semantic attempt order or unique native omission coverage changed");
}

const std::map<std::string, std::string> kMentionReasons = {{"unknown_role", "its role is not one of the configured entity_roles"},
    {"citation_mismatch", "it cites a window other than the one it was read from"}, {"native_span_missing", "its surface text (at the stated occurrence) is not in the window"}};
const std::map<std::string, std::string> kRelationReasons = {{"endpoint_quarantined", "an endpoint mention was refused or does not exist"},
    {"unknown_relation", "its rule is not one of the configured relation_rules"}, {"endpoint_role_mismatch", "an endpoint's role is not allowed by the rule"},
    {"citation_mismatch", "it cites a window other than the one it was read from"}};

}  // namespace

Value project(const Recipe& recipe, const ResearchGraph& graph, const std::string& document_id, const GraphDocument& document, const Value& proposal,
              size_t start, size_t end, long long omitted, const Value& review, const Value& selection, const Value& ref) {
    const Value &policy = recipe.semantics, &call = at(proposal, "model_call");
    const std::string window = window_name(start, end);
    if (!has(policy, "window_selection")) {
        if (!selection.is_null() || !ref.is_null() || (omitted != 0 && omitted != static_cast<long long>(py_len(document.text) - end)))
            refuse(window + "unselected window carries a selection or omits " + std::to_string(omitted) + " chars that are not the text after it");
    } else {
        if (selection.is_null() || ref.is_null() || str(selection, "graph_document_id") != document_id) refuse(window + "selected window lacks its selection plan for this document");
        try {
            check_selection(selection, document, policy);
            check_attempt(selection, ref, static_cast<size_t>(num(ref, "window_index")), start, end, omitted);
        } catch (const SpecError& e) {
            refuse(window + "selection does not bind this window (" + e.what() + ")");
        }
    }
    if (has(policy, "verification") == review.is_null()) refuse(window + "verification policy and review must be present together");
    if (!review.is_null()) check_review(recipe, proposal, review, document, start, end);
    check_proposal(recipe, proposal, document, start, end);
    const Value citation = window_citation(document, start, end);
    const std::string reference = citation_id(citation), revision = prompt_of("semantic_extract", recipe) + "@" + str(at(call, "service"), "model_id") + "@" + str(at(call, "service"), "revision");
    const double sure = at(recipe.graph, "semantic_min_confidence").as_number();
    std::map<std::string, std::string> names_judged;
    std::map<long long, std::string> relations_judged;
    for (const auto& m : list(review, "mentions")) names_judged[str(m, "key")] = str(m, "verdict");
    for (const auto& r : list(review, "relations")) relations_judged[num(r, "index")] = str(r, "verdict");
    const auto judged = [](const std::string& v) { return v == "unsupported" ? "review_unsupported" : v == "ambiguous" ? "review_ambiguous" : ""; };

    Array entities, no_names, no_relations;
    ById nodes, edges, held;
    std::map<std::string, Value> by_key;
    EdgeFacts claim;
    claim.claim_status = "model_asserted";
    claim.model_request_sha256 = at(call, "request_sha256");
    for (const auto& m : list(proposal, "mentions")) {
        const auto &surface = str(m, "surface"), &key = str(m, "key");
        const auto places = occurrences(str(citation, "quote"), surface);
        const auto nth = static_cast<size_t>(num(m, "occurrence"));
        const std::string reason = !contains(strings(policy, "entity_roles"), str(m, "role")) ? "unknown_role" : str(m, "citation_id") != reference ? "citation_mismatch"
                                   : nth >= places.size() ? "native_span_missing" : judged(names_judged[key]);
        if (!reason.empty()) {
            if (review.is_null()) refuse(window + "mention '" + key + "' ('" + py_prefix(surface, 60) + "') refused: " + kMentionReasons.at(reason));
            no_names.push_back(object({{"key", key}, {"reason", reason}}));
            continue;
        }
        const size_t from = start + places[nth], to = from + py_len(surface);
        // Its place on this version of the page makes the node, never the name alone.
        const Value node = graph.node(str(m, "role"), document_id + ":" + std::to_string(from) + ":" + std::to_string(to), surface, "ghimera-source-mention/1");
        const Value span = text_evidence(document_id, document.sha256, document.text, from, to, document.pdf_reading);
        entities.push_back(object({{"key", key}, {"node", node}, {"evidence", span}, {"confidence", at(m, "confidence")}}));
        by_key[key] = node;
        claim.evidence = Array{span};
        claim.confidence = at(m, "confidence");
        const Value edge = graph.edge(str(policy, "mention_rule"), document_id, str(node, "id"), revision, claim);
        if (at(m, "confidence").as_number() >= sure) nodes.put(node), edges.put(edge);
        else held.put(edge);
    }
    std::map<std::string, const Value*> rules;
    for (const auto& r : list(recipe.graph, "relations")) rules[str(r, "name")] = &r;
    claim.evidence = Array{text_evidence(document_id, document.sha256, document.text, start, end, document.pdf_reading)};
    long long index = -1;
    for (const auto& r : list(proposal, "relations")) {
        ++index;
        const auto from = by_key.find(str(r, "source")), to = by_key.find(str(r, "target"));
        const auto& name = str(r, "rule");
        std::string reason;
        if (from == by_key.end() || to == by_key.end()) reason = "endpoint_quarantined";
        else if (!contains(strings(policy, "relation_rules"), name) || !rules.count(name)) reason = "unknown_relation";
        else if (!contains(strings(*rules[name], "source_roles"), str(from->second, "role")) || !contains(strings(*rules[name], "target_roles"), str(to->second, "role"))) reason = "endpoint_role_mismatch";
        else if (strings(r, "citation_ids") != std::vector<std::string>{reference}) reason = "citation_mismatch";
        else reason = judged(relations_judged[index]);
        if (!reason.empty()) {
            if (review.is_null())
                refuse(window + "relation " + std::to_string(index) + " (" + name + " " + str(r, "source") + "->" + str(r, "target") + ") refused: " + kRelationReasons.at(reason));
            no_relations.push_back(object({{"index", index}, {"reason", reason}}));
            continue;
        }
        claim.confidence = at(r, "confidence"), claim.valid_from = at(r, "valid_from"), claim.valid_to = at(r, "valid_to");
        const auto &source = str(from->second, "id"), &target = str(to->second, "id");
        const Value edge = graph.edge(name, source, target, revision, claim);
        if (at(r, "confidence").as_number() >= sure && nodes.find(source) && nodes.find(target)) edges.put(edge);
        else held.put(edge);
    }
    return record("SemanticWindow", object({{"schema", review.is_null() ? "ghimera.semantic-window/1" : "ghimera.semantic-window/2"}, {"policy_digest", digest(policy)}, {"source_url", document.url},
        {"document_sha256", document.sha256}, {"text_sha256", at(citation, "text_sha256")}, {"graph_document_id", document_id}, {"start", start}, {"end", end}, {"omitted_chars", omitted},
        {"selection", ref}, {"proposal", proposal}, {"entities", entities}, {"nodes", nodes.items()}, {"edges", edges.items()}, {"held_edges", held.items()}, {"review", review},
        {"excluded_mentions", no_names}, {"excluded_relations", no_relations}}), "semantic window");
}

// ── the job ─────────────────────────────────────────────────────────────────
namespace {

std::string sentence(const std::string& text) {
    const std::string one = collapse(text);
    return py_len(one) <= 400 ? one : py_prefix(one, 397) + "...";
}

Value document_record(const GraphDocument& d) { return d.record.is_null() ? object({{"url", d.url}, {"sha256", d.sha256}, {"text", d.text}}) : d.record; }

}  // namespace

SemanticStage::SemanticStage(const Recipe& recipe, AiModel& extractor, AiModel* reviewer) : recipe_(recipe), extractor_(extractor), reviewer_(reviewer) {
    if (recipe.semantics.is_null()) throw SpecError("semantic extraction needs [semantics]");
    if (has(recipe.semantics, "verification") != (reviewer != nullptr)) throw SpecError("semantic verification policy and reviewer must be supplied together");
}

void SemanticStage::extract(const std::string& question, const GraphDocument& document, const std::string& document_id, ResearchGraph& graph, RunLog& log, bool record_every_refusal) {
    const Value &policy = recipe_.semantics, &failure = at(policy, "failure");
    const auto& service = extractor_service(recipe_);
    need(graph.config_digest() == digest(recipe_.graph), "the graph is of another recipe");
    const Value model = model_identity(service.record);
    const size_t total = py_len(document.text);
    Value plan;
    std::vector<std::pair<size_t, size_t>> spans;
    if (has(policy, "window_selection")) {
        // A run that is taken up again keeps to the passages it had chosen.
        for (const auto& row : log.rows())
            if (str(at(row, "semantic_selection"), "graph_document_id") == document_id) plan = at(row, "semantic_selection");
        if (plan.is_null()) {
            try {
                plan = select_passages(recipe_, document, document_id, question, log.rows());
            } catch (const SpecError& e) {
                refuse(e.what());
            }
            log.add("semantic_selection", object({{"url", document.url}, {"semantic_selection", plan}, {"reason", "intent_ranked_native_window_selection"}}));
        }
        for (const auto& w : list(at(plan, "context"), "windows")) spans.emplace_back(num(w, "start"), num(w, "end"));
    } else {
        const auto size = static_cast<size_t>(num(policy, "window_chars"));
        for (size_t at = 0; at < std::min(total, size * static_cast<size_t>(num(policy, "max_windows_per_document"))); at += size) spans.emplace_back(at, std::min(at + size, total));
    }
    for (size_t number = 0; number < spans.size(); ++number) {
        const auto [start, end] = spans[number];
        bool told = false;
        for (const auto& row : log.rows())
            for (const char* outcome : {"semantic_window", "semantic_refusal"})
                if (const Value& held = at(row, outcome); str(held, "graph_document_id") == document_id && num(held, "start") == static_cast<long long>(start)) {
                    if (outcome == std::string("semantic_refusal") && !at(held, "continued").as_bool()) throw RunStops(str(row, "refusal"), str(row, "detail"));
                    told = true;
                }
        if (told) continue;
        const long long omitted = number + 1 < spans.size() ? 0 : plan.is_null() ? static_cast<long long>(total - end) : num(at(plan, "context"), "omitted_chars");
        const Value ref = plan.is_null() ? Value() : object({{"selection_sha256", digest(plan)}, {"window_index", number}});
        Array reviews;  // the places of their rows
        Value proposal, call;
        std::string phase = "extract";
        const auto failed = [&](const AiError& e, bool may_continue) {
            Value refusal;
            bool continued = false;
            if (!failure.is_null() || record_every_refusal || !plan.is_null()) {
                const auto recovered = std::count_if(log.rows().begin(), log.rows().end(), [](const Value& row) { return has(row, "semantic_refusal") && at(at(row, "semantic_refusal"), "continued").as_bool(); });
                continued = may_continue && !failure.is_null() && phase != "projection" && contains(strings(failure, "allowed_refusals"), e.code) && recovered < num(failure, "max_failed_windows_per_run");
                refusal = object({{"schema", "ghimera.semantic-refusal/1"}, {"policy_digest", digest(policy)}, {"graph_document_id", document_id}, {"source_url", document.url},
                    {"document_sha256", document.sha256}, {"text_sha256", sha256_hex(document.text)}, {"start", start}, {"end", end}, {"omitted_chars", omitted}, {"phase", phase}, {"proposal", proposal},
                    {"review_sequences", reviews}, {"continued", continued}, {"selection", ref}});
            }
            const std::string said = e.what();
            const std::string detail = sentence(starts_with(said, "window ") ? said
                : "window " + std::to_string(start) + "-" + std::to_string(end) + " (" + phase + ", " + std::to_string(total) + "-char page): " + said);
            log.add("semantic", object({{"url", document.url}, {"refusal", e.code}, {"model", model}, {"model_call", call}, {"semantic_refusal", refusal}, {"reason", "semantic_window_refused"}, {"detail", detail}}));
            if (continued) return;
            if (!refusal.is_null()) throw RunStops(e.code, detail);
            throw Refused(e.code, detail);
        };
        try {
            Array records{document_record(document), policy};
            if (const Value contract = graph_contract(recipe_); !contract.is_null()) records.push_back(contract);
            if (!plan.is_null()) records.push_back(plan), records.push_back(ref);
            const Value extracted = logged_call(recipe_, log, "semantic_extract", service.record, document.url, records, object({{"intent", question}, {"start", start}, {"end", end}}), [&] {
                return record("SemanticProposal", ask(extractor_, service, extraction_job(recipe_, question, document, start, end)));
            });
            call = at(extracted, "model_call");
            check_proposal(recipe_, extracted, document, start, end);
            proposal = extracted;
            phase = "review";
            const Value reviewed = review(question, document, start, end, proposal, log, plan, ref, reviews);
            phase = "projection";
            const Value window = project(recipe_, graph, document_id, document, proposal, start, end, omitted, reviewed, plan, ref);
            graph.append(list(window, "nodes"), list(window, "edges"));
            log.add("semantic", object({{"url", document.url}, {"model", model}, {"model_call", call}, {"reason", "source_local_model_assertions"}, {"semantic_window", window}}));
        } catch (const CallRefused& e) {
            if (phase == "extract") call = e.evidence;
            failed(e, true);
        } catch (const AiError& e) {
            failed(e, true);
        } catch (const SpecError& e) {
            failed(Refused("semantic_extraction_failed", std::string("model answer shape failed validation: ") + e.what()), true);
        }
    }
}

Value SemanticStage::review(const std::string& question, const GraphDocument& document, size_t start, size_t end, const Value& proposal, RunLog& log, const Value& plan, const Value& ref, Array& rows) {
    if (!reviewer_) return {};
    const Value& check = verification(recipe_);
    const auto& service = review_service(recipe_);
    const bool parts = version(check) == '4';
    const Array selections = parts ? review_selections(check, proposal) : Array{Value()};
    // Every request is measured before the first one is sent.
    for (const auto& s : selections) check_size(recipe_, service, review_job(recipe_, question, document, start, end, proposal, s));
    if (!parts) return review_once(question, document, start, end, proposal, log, {}, plan, ref, rows);
    Array done;
    for (const auto& s : selections) done.push_back(record("ReviewPart", object({{"selection", s}, {"review", review_once(question, document, start, end, proposal, log, s, plan, ref, rows)}})));
    return assemble_review(proposal, done);
}

Value SemanticStage::review_once(const std::string& question, const GraphDocument& document, size_t start, size_t end, const Value& proposal, RunLog& log, const Value& selection,
                                 const Value& plan, const Value& ref, Array& rows) {
    const auto& service = review_service(recipe_);
    Array records{document_record(document), recipe_.semantics, proposal};
    for (const Value& more : {selection, plan, ref})
        if (!more.is_null()) records.push_back(more);
    Value row = object({{"url", document.url}, {"model", model_identity(service.record)}, {"semantic_review_selection", selection}});
    const auto refused = [&](const AiError& e, const Value& call) {
        row.set("model_call", call), row.set("refusal", e.code), row.set("reason", "semantic_review_refused");
        rows.push_back(at(log.add("semantic_review", row), "sequence"));
        throw Refused(e.code, e.what());
    };
    try {
        const Value review = logged_call(recipe_, log, "semantic_review", service.record, document.url, records, object({{"intent", question}, {"start", start}, {"end", end}}), [&] {
            const ModelJob job = review_job(recipe_, question, document, start, end, proposal, selection);
            const Value answer = ask(*reviewer_, service, job);
            const auto unusable = [&](const std::string& why, const char* reason) -> CallRefused {
                Value call = with(at(answer, "model_call"), "outcome", "refused");
                if (!selection.is_null()) call.set("output_contract_failure", object({{"schema", "ghimera.model-output-contract/1"}, {"reason", reason}}));
                return {"semantic_extraction_failed", why, record("Call", call)};
            };
            Value finished;
            try {
                finished = finish_review(recipe_, document, start, end, selection, record(job.reply, answer));
            } catch (const std::exception& e) {
                throw unusable(e.what(), "semantic_review_normalization_failed");
            }
            try {
                // A whole review of the fourth version is made of parts; each part is held to its selection here.
                check_review(recipe_, proposal, finished, document, start, end, selection);
            } catch (const std::exception& e) {
                throw unusable(e.what(), "semantic_review_source_binding_failed");
            }
            return finished;
        });
        row.set("model_call", at(review, "model_call")), row.set("semantic_review", review), row.set("reason", "independent_source_check");
        rows.push_back(at(log.add("semantic_review", row), "sequence"));
        return review;
    } catch (const CallRefused& e) {
        refused(e, e.evidence);
    } catch (const AiError& e) {
        refused(e, {});
    }
    return {};
}

void check_semantic_rows(const Recipe& recipe, const Array& rows) {
    const auto need = [](bool holds, const char* rule) { if (!holds) throw SpecError(rule); };
    check_selection_rows(recipe, rows);
    const Value &policy = recipe.semantics, &check = at(policy, "verification");
    std::vector<const Value*> reviews;
    std::set<long long> used;
    long long continued = 0;
    bool stopped = false, extracted = false;
    for (const auto& row : rows) {
        const auto& event = str(row, "event");
        if (event != "semantic" && event != "semantic_review") continue;
        need(!policy.is_null() && !stopped, "semantic work needs its policy and cannot continue beyond a terminal refusal");
        const Value& call = at(row, "model_call");
        const auto bound = [&](const Value& service, const char* task, const std::string& revision) {
            need(at(row, "model") == model_identity(service) && (call.is_null() || (at(call, "service") == service && str(call, "task") == task && str(call, "prompt_revision") == revision)),
                 "semantic calls must bind their configured service");
        };
        if (event == "semantic_review") {
            need(!check.is_null() && has(row, "url") && (version(check) == '4') == has(row, "semantic_review_selection") && (!has(row, "semantic_review") || profile_matches(check, at(row, "semantic_review"))),
                 "semantic reviews require their configured verification");
            bound(review_service(recipe).record, "semantic_review", prompt_of("semantic_review", recipe));
            reviews.push_back(&row);
            continue;
        }
        extracted = true;
        bound(extractor_service(recipe).record, "semantic_extract", prompt_of("semantic_extract", recipe));
        if (const Value& failed = at(row, "semantic_refusal"); !failed.is_null()) {
            need(str(failed, "policy_digest") == digest(policy), "semantic refusal differs from its extraction/failure policy");
            need(!has(failed, "proposal") || str(at(at(failed, "proposal"), "model_call"), "outcome") == "success", "failed review retains its unchanged successful extractor call");
            Array expected;
            for (const Value* r : reviews)
                if (!used.count(num(*r, "sequence"))) {
                    need(at(*r, "url") == at(row, "url"), "failed review cannot borrow a different source observation");
                    expected.push_back(at(*r, "sequence")), used.insert(num(*r, "sequence"));
                }
            need(list(failed, "review_sequences") == expected, "failed review requires each exact earlier unused review record");
            if (at(failed, "continued").as_bool()) {
                const Value& allowed = at(policy, "failure");
                need(!allowed.is_null() && contains(strings(allowed, "allowed_refusals"), str(row, "refusal")) && ++continued <= num(allowed, "max_failed_windows_per_run"),
                     "semantic continuation exceeds its explicit failure allowance");
            } else stopped = true;
        }
        const Value& window = at(row, "semantic_window");
        if (window.is_null()) continue;
        const Value& review = at(window, "review");
        need(str(window, "policy_digest") == digest(policy), "semantic window must bind its effective extraction policy");
        need(check.is_null() == review.is_null(), "semantic window cannot omit its required independent check");
        if (review.is_null()) continue;
        Array parts = list(review, "parts");
        if (parts.empty()) parts.push_back(object({{"review", review}}));
        for (const auto& part : parts) {
            const Value* match = nullptr;
            for (const Value* r : reviews)
                if (at(*r, "url") == at(row, "url") && at(*r, "semantic_review") == at(part, "review") && at(*r, "semantic_review_selection") == at(part, "selection")) {
                    need(!match, "reviewed projection requires each exact earlier review observation");
                    match = r;
                }
            need(match && used.insert(num(*match, "sequence")).second, "reviewed projection requires each exact earlier review observation");
        }
    }
    need(reviews.empty() || extracted, "semantic review requires its extraction observation");
}

// ── passages closest to the question ────────────────────────────────────────
namespace {

using Spans = std::vector<std::pair<long long, long long>>;

std::pair<Spans, Array> pick_spans(const Value& scored, long long max_windows, long long max_chars, long long window_chars, long long padding) {
    std::vector<const Value*> seeds;
    for (const auto& w : list(scored, "windows")) seeds.push_back(&w);
    const auto order = [](const Value* s) { return std::tuple(-at(*s, "cosine").as_number(), num(*s, "start"), num(*s, "end")); };
    std::sort(seeds.begin(), seeds.end(), [&](const Value* a, const Value* b) { return order(a) < order(b); });
    Spans spans;
    std::set<std::string> omissions;
    if (num(scored, "omitted_chars")) omissions.insert("scoring_omissions");
    const auto length = [](const Spans& all) { long long sum = 0; for (const auto& [a, b] : all) sum += b - a; return sum; };
    for (const Value* seed : seeds) {
        const long long from = num(*seed, "start"), to = num(*seed, "end"), size = to - from, room = max_chars - length(spans);
        if (std::any_of(spans.begin(), spans.end(), [&](const auto& s) { return s.first <= from && to <= s.second; })) continue;
        if (size > std::min(window_chars, room)) { omissions.insert("max_chars"); continue; }
        const long long extra = std::min({2 * padding, window_chars - size, room - size});
        const long long start = std::max(0LL, from - extra / 2), end = std::min(num(scored, "total_chars"), to + extra - (from - start));
        std::pair merged{start, end};
        Spans rest;
        for (const auto& s : spans) {
            if (s.first <= end && start <= s.second) merged = {std::min(merged.first, s.first), std::max(merged.second, s.second)};
            else rest.push_back(s);
        }
        if (merged.second - merged.first > window_chars || static_cast<long long>(rest.size()) >= max_windows) { omissions.insert("max_windows"); continue; }
        if (length(rest) + merged.second - merged.first > max_chars) { omissions.insert("max_chars"); continue; }
        rest.push_back(merged);
        std::sort(rest.begin(), rest.end());
        spans = rest;
    }
    if (spans.empty()) throw SpecError("no scored original window fits the configured judgment context");
    return {spans, Array(omissions.begin(), omissions.end())};
}

const Value& parsed(const Value& row) {
    for (const char* key : {"document_parse", "extraction", "source_feed"})
        if (has(row, key)) return at(row, key);
    return at(row, "document_parse");
}
std::string parsed_text(const Value& reading) { return has(reading, "text_sha256") ? str(reading, "text_sha256") : sha256_hex(str(reading, "text")); }

void check_original(const GraphDocument& d) {
    if (!d.pdf_reading.is_null()) throw SpecError("scored native selection does not relabel generated PDF readings");
}

// The scoring row's proof that it scored this source's own text: the parser's row, then the text, then the scores.
Value check_scoring(const Array& rows, const Value& scored, const std::string& url, const std::string& sha256) {
    const auto need = [](bool holds, const char* rule) { if (!holds) throw SpecError(rule); };
    const Value& proof = at(scored, "scoring_source");
    const auto held = static_cast<size_t>(num(proof, "reading_sequence"));
    need(!proof.is_null() && held < static_cast<size_t>(num(scored, "sequence")) && str(proof, "source_url") == url && str(proof, "source_sha256") == sha256,
         "scored context requires native source-bound scoring, not legacy text equality");
    const Value &reading_row = rows[held], &native = at(reading_row, "scoring_reading");
    need(!native.is_null() && num(native, "parser_sequence") < num(reading_row, "sequence") && wire_digest(reading_row) == str(proof, "reading_sha256") && at(native, "source_url") == at(proof, "source_url") &&
             at(native, "source_sha256") == at(proof, "source_sha256") && at(native, "text_sha256") == at(proof, "text_sha256"),
         "source reading must be committed before its encoder invocation");
    const Value &parser = rows[static_cast<size_t>(num(native, "parser_sequence"))], &reading = parsed(parser);
    need(!reading.is_null() && str(parser, "event") == "extraction" && !has(parser, "refusal") && str(parser, "url") == url && str(reading, "source_url") == url && str(reading, "source_sha256") == sha256 &&
             wire_digest(reading) == str(native, "parser_sha256") && at(at(scored, "similarity"), "text_sha256") == at(proof, "text_sha256") && parsed_text(reading) == str(proof, "text_sha256"),
         "scoring source drifted from its original parser operation");
    return proof;
}

}  // namespace

void score_passages(RunLog& log, Encoder& encoder, const Passages& limits, const GraphDocument& document, const std::string& question) {
    check_original(document);
    const Value* parser = nullptr;
    for (const auto& row : log.rows())
        if (str(row, "event") == "extraction" && !has(row, "refusal") && str(row, "url") == document.url && str(parsed(row), "source_sha256") == document.sha256 && parsed_text(parsed(row)) == sha256_hex(document.text)) parser = &row;
    if (!parser) throw SpecError("native scoring requires its exact prior parser observation");
    const std::string text_sha256 = sha256_hex(document.text), goal = sha256_hex(question);
    const Value reading = object({{"schema", "ghimera.scoring-native-reading/1"}, {"source_url", document.url}, {"source_sha256", document.sha256}, {"text_sha256", text_sha256},
        {"parser_sequence", at(*parser, "sequence")}, {"parser_sha256", wire_digest(parsed(*parser))}, {"native_text", document.text}});
    const Value held = log.add("scoring_source", object({{"url", document.url}, {"scoring_reading", reading}, {"reason", "private_native_reading_before_encoding_not_accepted_content"}}));

    // The passages with most of the question's words, when there are more than may be scored.
    const Chars chars(document.text);
    const auto total = static_cast<long long>(chars.size());
    std::vector<std::string> terms;
    for (const auto& term : py_split(utf8_casefold(question)))
        if (!contains(terms, term)) terms.push_back(term);
    struct Window { long long start, end; int hits; std::string text; };
    std::vector<Window> windows;
    if (limits.window_chars <= limits.overlap_chars) throw SpecError("scoring windows require bounded overlap");
    for (long long start = 0; start < total; start += limits.window_chars - limits.overlap_chars) {
        Window w{start, std::min(total, start + limits.window_chars), 0, {}};
        w.text = chars.slice(static_cast<size_t>(w.start), static_cast<size_t>(w.end));
        if (py_strip(w.text).empty()) continue;
        const std::string folded = utf8_casefold(w.text);
        for (const auto& term : terms) w.hits += folded.find(term) != std::string::npos;
        windows.push_back(std::move(w));
    }
    std::stable_sort(windows.begin(), windows.end(), [](const Window& a, const Window& b) { return a.hits > b.hits; });
    if (static_cast<long long>(windows.size()) > limits.max_windows) windows.resize(static_cast<size_t>(limits.max_windows));
    std::sort(windows.begin(), windows.end(), [](const Window& a, const Window& b) { return a.start < b.start; });
    if (windows.empty()) throw Refused("extraction_failed", "the page has no text to score");
    std::vector<std::string> texts;
    for (const auto& w : windows) texts.push_back(w.text);

    const auto unit = [&](const std::vector<float>& raw) {
        if (raw.size() != encoder.dimensions()) throw Refused("adapter_contract", "the encoder's vectors have another length than its model's");
        double scale = 0, square = 0;
        for (const float x : raw) scale = std::max(scale, std::abs(static_cast<double>(x)));
        if (!std::isfinite(scale) || scale == 0) throw Refused("adapter_contract", "the encoder gave no usable vector");
        std::vector<double> out;
        for (const float x : raw) out.push_back(x / scale), square += out.back() * out.back();
        for (double& x : out) x /= std::sqrt(square);
        return out;
    };
    const auto asked = encoder.encode({question}, true), answered = encoder.encode(texts, false);
    if (asked.size() != 1 || answered.size() != texts.size()) throw Refused("adapter_contract", "the encoder left out a text");
    const auto wanted = unit(asked[0]);
    Array scores, vector;
    double best = -1;
    long long covered = 0, reached = 0;
    for (const float x : asked[0]) vector.push_back(static_cast<double>(x));
    for (size_t i = 0; i < windows.size(); ++i) {
        const auto v = unit(answered[i]);
        double cosine = 0;
        for (size_t j = 0; j < v.size(); ++j) cosine += v[j] * wanted[j];
        cosine = std::clamp(cosine, -1.0, 1.0);
        best = std::max(best, cosine);
        covered += std::max(0LL, windows[i].end - std::max(windows[i].start, reached)), reached = std::max(reached, windows[i].end);
        scores.push_back(object({{"start", windows[i].start}, {"end", windows[i].end}, {"text_sha256", sha256_hex(texts[i])}, {"cosine", cosine}, {"reference_source_id", "intent:" + goal}, {"reference_text_sha256", goal}}));
    }
    const Value references = object({{"schema", "chimera.embedding-references/1"}, {"model_id", encoder.identity()}, {"revision", encoder.identity()}, {"text_prefix", ""}, {"dimensions", encoder.dimensions()},
        {"chunks", Array{object({{"source_id", "intent:" + goal}, {"text_sha256", goal}, {"vector", vector}})}}});
    log.add("scoring", object({{"url", document.url}, {"model", object({{"model_id", encoder.identity()}, {"revision", encoder.identity()}, {"location", "self_hosted"}})}, {"reason", "intent_cosine_not_probability"},
        {"similarity", object({{"schema", "chimera.similarity/1"}, {"text_sha256", text_sha256}, {"references_sha256", wire_digest(references)}, {"goal_sha256", goal}, {"total_chars", total}, {"selected_chars", covered},
            {"omitted_chars", total - covered}, {"windows", scores}, {"links", Value::array()}, {"omitted_links", 0}, {"document_cosine", best}})},
        {"scoring_source", object({{"schema", "ghimera.scoring-source/1"}, {"source_url", document.url}, {"source_sha256", document.sha256}, {"text_sha256", text_sha256}, {"reading_sequence", at(held, "sequence")},
            {"reading_sha256", wire_digest(held)}})}}));
}

Value select_passages(const Recipe& recipe, const GraphDocument& document, const std::string& document_id, const std::string& question, const Array& rows) {
    const Value &policy = recipe.semantics, &limits = at(policy, "window_selection");
    if (limits.is_null()) throw SpecError("ranked semantics requires its explicit intent-scoring policy");
    check_original(document);
    const std::string text_sha256 = sha256_hex(document.text), goal = sha256_hex(question);
    const Value* row = nullptr;
    for (const auto& r : rows) {
        const Value &scored = at(r, "similarity"), &source = at(r, "scoring_source");
        if (!scored.is_null() && str(scored, "text_sha256") == text_sha256 && str(scored, "goal_sha256") == goal && str(source, "source_url") == document.url && str(source, "source_sha256") == document.sha256) row = &r;
    }
    if (!row) throw SpecError("ranked semantics requires a current original-source scoring observation");
    const Value& scored = at(*row, "similarity");
    const Value proof = check_scoring(rows, *row, document.url, document.sha256);
    const Chars chars(document.text);
    const auto slice = [&](const Value& w) { return chars.slice(static_cast<size_t>(num(w, "start")), static_cast<size_t>(num(w, "end"))); };
    for (const auto& seed : list(scored, "windows"))
        if (str(seed, "reference_text_sha256") != goal || str(seed, "reference_source_id") != "intent:" + goal || sha256_hex(slice(seed)) != str(seed, "text_sha256"))
            throw SpecError("selection requires its exact original source/intent scoring observation");
    const auto [spans, omissions] = pick_spans(scored, num(policy, "max_windows_per_document"), num(limits, "max_selected_chars"), num(policy, "window_chars"), num(limits, "padding_chars"));
    Array windows;
    long long selected = 0;
    for (const auto& [start, end] : spans) {
        Array anchors;
        for (const auto& seed : list(scored, "windows"))
            if (start <= num(seed, "start") && num(seed, "end") <= end) anchors.push_back(seed);
        const std::string text = chars.slice(static_cast<size_t>(start), static_cast<size_t>(end));
        windows.push_back(object({{"start", start}, {"end", end}, {"text", text}, {"text_sha256", sha256_hex(text)}, {"anchors", anchors}}));
        selected += end - start;
    }
    return record("Selection", object({{"schema", "ghimera.semantic-selection/1"}, {"policy_sha256", digest(policy)}, {"graph_document_id", document_id},
        {"context", object({{"schema", "ghimera.scored-native-context/1"}, {"source_url", document.url}, {"source_sha256", document.sha256}, {"text_sha256", text_sha256}, {"goal_sha256", goal},
            {"references_sha256", at(scored, "references_sha256")}, {"scoring_sequence", at(*row, "sequence")}, {"scoring_sha256", wire_digest(*row)}, {"scoring_source", proof}, {"total_chars", chars.size()},
            {"selected_chars", selected}, {"omitted_chars", static_cast<long long>(chars.size()) - selected}, {"windows", windows}, {"omissions", omissions}})}}), "selection");
}

namespace {
bool within(const Value& context, const Value& policy) {
    const auto& windows = list(context, "windows");
    return static_cast<long long>(windows.size()) <= num(policy, "max_windows_per_document") && num(context, "selected_chars") <= num(at(policy, "window_selection"), "max_selected_chars") &&
           std::all_of(windows.begin(), windows.end(), [&](const Value& w) { return num(w, "end") - num(w, "start") <= num(policy, "window_chars"); });
}
bool exact(const Value& context, const std::string& text) {
    const Chars chars(text);
    const auto& windows = list(context, "windows");
    return num(context, "total_chars") == static_cast<long long>(chars.size()) && std::all_of(windows.begin(), windows.end(), [&](const Value& w) {
        return str(w, "text") == chars.slice(static_cast<size_t>(num(w, "start")), static_cast<size_t>(num(w, "end")));
    });
}
}  // namespace

void check_selection(const Value& selection, const GraphDocument& document, const Value& policy) {
    const Value& context = at(selection, "context");
    check_original(document);
    if (!has(policy, "window_selection") || str(selection, "policy_sha256") != digest(policy) || str(context, "source_url") != document.url || str(context, "source_sha256") != document.sha256 ||
        str(context, "text_sha256") != sha256_hex(document.text) || !within(context, policy) || !exact(context, document.text))
        throw SpecError("semantic selection differs from its original source or effective bounds");
}

std::map<std::string, Value> check_selection_rows(const Recipe& recipe, const Array& rows) {
    const auto need = [](bool holds, const char* rule) { if (!holds) throw SpecError(rule); };
    const Value &policy = recipe.semantics, &limits = at(policy, "window_selection");
    std::map<std::string, Value> plans;
    std::map<std::string, size_t> tried;
    for (const auto& row : rows) {
        if (const Value& plan = at(row, "semantic_selection"); !plan.is_null()) {
            const Value& context = at(plan, "context");
            const auto at_row = static_cast<size_t>(num(context, "scoring_sequence"));
            need(!limits.is_null() && str(plan, "policy_sha256") == digest(policy) && within(context, policy) && at_row < static_cast<size_t>(num(row, "sequence")), "semantic selection requires one bounded original policy/source plan");
            const Value &scored_row = rows[at_row], &scored = at(scored_row, "similarity");
            need(!scored.is_null() && wire_digest(scored_row) == str(context, "scoring_sha256") && at(scored, "text_sha256") == at(context, "text_sha256") && at(scored, "goal_sha256") == at(context, "goal_sha256") &&
                     at(scored, "total_chars") == at(context, "total_chars") && at(scored, "references_sha256") == at(context, "references_sha256"),
                 "semantic selection must bind its exact earlier raw-source scoring row");
            const Value proof = check_scoring(rows, scored_row, str(context, "source_url"), str(context, "source_sha256"));
            need(proof == at(context, "scoring_source"), "semantic selection must retain its original parser operation");
            need(exact(context, str(at(rows[static_cast<size_t>(num(proof, "reading_sequence"))], "scoring_reading"), "native_text")), "padded semantic windows must replay from the original retained native reading");
            const auto [spans, omissions] = pick_spans(scored, num(policy, "max_windows_per_document"), num(limits, "max_selected_chars"), num(policy, "window_chars"), num(limits, "padding_chars"));
            Spans chosen;
            for (const auto& w : list(context, "windows")) {
                chosen.emplace_back(num(w, "start"), num(w, "end"));
                Array anchors;
                for (const auto& seed : list(scored, "windows"))
                    if (num(w, "start") <= num(seed, "start") && num(seed, "end") <= num(w, "end")) anchors.push_back(seed);
                need(anchors == list(w, "anchors"), "semantic selection anchors must bind the original intent and scores");
            }
            need(chosen == spans && omissions == list(context, "omissions"), "semantic selection must replay the exact bounded native ranking");
            need(plans.emplace(str(plan, "graph_document_id"), plan).second, "semantic selection requires one bounded original policy/source plan");
        }
        const Value& seen = has(row, "semantic_window") ? at(row, "semantic_window") : at(row, "semantic_refusal");
        if (seen.is_null()) continue;
        if (limits.is_null()) {
            need(!has(seen, "selection"), "semantic selection metadata requires its original opt-in policy");
            continue;
        }
        const auto& id = str(seen, "graph_document_id");
        need(plans.count(id) && at(seen, "source_url") == at(at(plans[id], "context"), "source_url") && at(seen, "document_sha256") == at(at(plans[id], "context"), "source_sha256") &&
                 at(seen, "text_sha256") == at(at(plans[id], "context"), "text_sha256"),
             "semantic observations require their earlier original-source selection");
        check_attempt(plans[id], at(seen, "selection"), tried[id]++, static_cast<size_t>(num(seen, "start")), static_cast<size_t>(num(seen, "end")), num(seen, "omitted_chars"));
    }
    return plans;
}

ModelJob identity_job(const Recipe& recipe, const Value& payload) {
    const bool review = str(payload, "schema") == "ghimera.identity-review-request/1";
    const Value& request = review ? at(payload, "request") : payload;
    const char* reply = review ? "IdentityReview" : "IdentityProposal";
    return {{review ? "identity_review" : "identity_propose", str(request, "intent"), {},
             object({{"proposal_digest", digest(review ? at(payload, "proposal") : request)}, {"identity_request", payload}})}, reply, ai::reply_schema(reply)};
}

}  // namespace ghn::graph
