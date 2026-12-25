// Pages that cite, or are cited by, a page already kept ([references]): which of them a run follows, how far, and
// on which sites. Each decision is a row of the run's log, so a run that goes on knows what it has followed.
#pragma once
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "collect_scope.hpp"
#include "evidence.hpp"
#include "run_steps.hpp"

namespace ghn::ai {

struct ReferenceRules {
    bool follow_documents = false, discover_cited_by = false, observed_public = false;
    std::vector<std::string> denied_hosts;
    long long max_hops = 1, max_parents = 0, max_candidates_per_parent = 0, max_queued_per_run = 0, max_extra_hosts = 0, max_query_title_chars = 0;
    std::string cited_by_query_template;
};
ReferenceRules read_references(const json::Value& raw, const std::string& where = "references");
std::string cited_by_query(const ReferenceRules& rules, const KeptPage& page);
// The address a page writes, whole and without its fragment; empty when it is no web address.
std::string reference_url(const std::string& base, const std::string& written);
json::Value reference_source(const KeptPage& page);

class ReferenceBook {
public:
    // `research` is the recipe's [research] table or null: its site rules hold here too.
    ReferenceBook(std::optional<ReferenceRules> rules, double min_link_score, json::Value research)
        : rules_(std::move(rules)), min_link_score_(min_link_score), research_(std::move(research)) {}
    const std::optional<ReferenceRules>& rules() const { return rules_; }
    // Whether to look for pages that cite this one; once for each page.
    bool claim_query(const KeptPage& page);
    // Where the cited page may be read, or nothing. The decision goes into the log either way.
    // `reference` is a DocumentReference or SearchReference record; `origin`: the cited address that led to `page`.
    std::optional<Scope> consider(const KeptPage& page, const json::Value& reference, double score, const Scope& scope, long long hops,
                                  const std::set<std::string>& visited, StepLog& log, const std::optional<std::string>& origin);
    std::vector<std::string> hosts() const { return {hosts_.begin(), hosts_.end()}; }  // sites that only citations led to
    void restore(const StepRows& rows, const std::vector<std::string>& hosts);

private:
    using Page = std::pair<std::string, std::string>;  // address, digest
    std::optional<Scope> scope_for(const std::string& url, const Scope& scope);

    std::optional<ReferenceRules> rules_;
    double min_link_score_;
    json::Value research_;
    std::set<Page> queries_, parents_;
    std::set<std::string> queued_, hosts_;
    std::map<Page, long long> queued_by_parent_;
};

}  // namespace ghn::ai
