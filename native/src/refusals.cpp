#include "refusals.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <vector>

#include "spec.hpp"
#include "util.hpp"

namespace ghn {

namespace {

constexpr std::array kRefusals{
    Refusal{"robots_disallowed", "Robots denies this URL; use another seed or shelf ruling."},
    Refusal{"challenge_not_solved", "Challenge remains unresolved; configure a local challenge gateway or supply an authorized source session. "
                                    "Never treat a challenge as document content."},
    Refusal{"login_wall", "Login required; supply an authorized source session or another source."},
    Refusal{"paywall", "Subscription required; supply an entitled session or another source."},
    Refusal{"out_of_scope", "URL exceeds the exact-host scope or depth limit."},
    Refusal{"bound_exceeded", "One input exceeded an input bound and could not be cut; this page or call only."},
    Refusal{"content_type_unwanted", "Content type is outside the shelf's allowed types."},
    Refusal{"locator_drift", "Locators drifted; inspect the profile and extraction record."},
    Refusal{"extraction_failed", "Extraction failed; inspect the ledger and source bytes."},
    Refusal{"model_unavailable", "Model refused; configure an admitted served model."},
    Refusal{"no_crawl_egress", "No crawl_egress node; never use government-cloud egress."},
    Refusal{"adapter_contract", "Adapter violated its bounded result contract; inspect it."},
    Refusal{"fetch_failed", "Fetching failed; inspect route failure records."},
    Refusal{"graph_contract", "Graph vocabulary, citation, version or bound refused; inspect the configured profile."},
    Refusal{"graph_sink_failed", "Graph checkpoint was not acknowledged; preserve the journal and inspect its sink."},
    Refusal{"ledger_sink_failed", "Run journal could not be persisted or verified; preserve its files and inspect storage."},
    Refusal{"tor_required", "This source requires configured Tor routing; never try it directly."},
    Refusal{"tor_unavailable", "The required Tor path failed; inspect Tor without a direct retry."},
    Refusal{"invalid_onion_address", "Onion address encoding, version or checksum is invalid."},
    Refusal{"research_contract", "Research plan, scope or evidence violates its pinned contract."},
    Refusal{"unsupported_answer", "Answer support was not established; retain unresolved questions."},
    Refusal{"search_unavailable", "Grounded search failed; never invent replacement source URLs."},
    Refusal{"source_session_unavailable", "Bind the configured source-session credentials before collection; never discover them."},
    Refusal{"local_input_failed", "Local seed is unreadable, outside its admission policy, changed or unpinned."},
    Refusal{"semantic_extraction_failed", "Semantic extraction lacks valid native mentions, citations or configured ontology."},
};

const std::map<std::string_view, std::vector<const char*>>& removed_settings() {  // names in order: the first one found is reported
    static const std::map<std::string_view, std::vector<const char*>> removed{
        {"", {"byte_budget", "judge_budget", "page_budget", "wall_seconds"}},
        {"discovery.providers", {"byte_budget", "call_seconds_budget", "max_calls"}},
        {"identity_automation", {"max_proposal_calls", "max_review_calls"}},
        {"local_inputs", {"max_files_per_run", "max_total_bytes"}},
        {"model_work", {"max_input_bytes", "max_unanswered_calls"}},
        {"model_work.results", {"max_total_result_bytes"}},
        {"references", {"cited_by_query_budget"}},
        {"research", {"max_rounds", "query_budget"}},
        {"research.reranking", {"max_calls"}},
        {"run_encoding_recovery", {"max_total_result_bytes"}},
        {"scoring", {"encoding_call_budget", "encoding_char_budget"}},
        {"semantics", {"max_calls_per_run"}},
        {"semantics.verification", {"max_calls_per_run"}},
    };
    return removed;
}

std::string number(double v) {
    char text[32];
    std::snprintf(text, sizeof text, "%g", v);
    return text;
}

}  // namespace

std::span<const Refusal> refusals() { return kRefusals; }

std::string_view refusal_sentence(std::string_view code) {
    const auto found = std::find_if(kRefusals.begin(), kRefusals.end(), [&](const auto& one) { return one.code == code; });
    return found == kRefusals.end() ? std::string_view{} : found->sentence;
}

std::string refusal_detail(const std::string& text) {
    const auto line = collapse(text);
    return py_len(line) <= 400 ? line : py_prefix(line, 397) + "...";
}

std::string bound_detail(const std::string& bound, double used, double limit, const std::string& note) {
    return "input bound " + bound + " exceeded: " + number(used) + " over limit " + number(limit) + (note.empty() ? "" : "; " + note) +
           "; an input bound, not a spend limit";
}

GhimeraRefused::GhimeraRefused(std::string_view code, const std::string& detail, bool transient)
    : std::runtime_error(std::string(code) + ": " + std::string(refusal_sentence(code)) + " (" + refusal_detail(detail) + ")"),
      code_(code), detail_(refusal_detail(detail)), transient_(transient) {
    if (refusal_sentence(code).empty()) throw std::logic_error("no such refusal reason: " + code_);
}

void refuse_removed(const json::Value& table, std::string_view section, const std::string& where) {
    const auto found = removed_settings().find(section);
    if (found == removed_settings().end() || !table.is_object()) return;
    const auto place = where.empty() ? std::string(section) : where;
    for (const auto* key : found->second)
        if (table.has(key))
            throw SpecError("recipe key '" + (place.empty() ? "" : place + ".") + key +
                            "' is refused: the core no longer has run ceilings (removed in 0.4.12); delete the key");
}

void refuse_removed_settings(const json::Value& recipe) {
    for (const auto& [section, keys] : removed_settings()) {
        const auto* table = &recipe;
        if (!section.empty())
            for (const auto& name : split(std::string(section), '.')) table = table && table->is_object() ? table->find(name) : nullptr;
        if (!table) continue;
        if (!table->is_array()) refuse_removed(*table, section);
        else for (size_t i = 0; i < table->size(); ++i) refuse_removed(table->as_array()[i], section, std::string(section) + "[" + std::to_string(i) + "]");
    }
}

}  // namespace ghn
