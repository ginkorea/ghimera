// What a research run plans, keeps and counts, in the shapes of the Python core's records, with the rules that
// need no server: fitting a plan's searches to the limits, which sites may be read, and what the next plan is told.
#pragma once
#include <map>
#include <set>
#include <string>
#include <vector>

#include "collect.hpp"
#include "graph.hpp"
#include "page_record.hpp"

namespace ghn::research {

using json::Array;
using json::Value;
using Pages = std::vector<std::shared_ptr<const ai::KeptPage>>;

// The page and each other address it was found at with other bytes, every one of them citable.
Pages evidence_of(const Pages& pages);
graph::GraphDocument graph_document(const ai::KeptPage& page);  // the page as the graph sees it
Pages answer_order(const Pages& pages);  // the most helpful first; without those graded unrelated

// A search's text cut at a word, to at most `limit` characters.
std::string cut_query(const std::string& text, size_t limit);
struct Fitted {
    Array queries, omitted, truncated;  // SearchQuery, SearchQuery, QueryTruncation
};
Fitted cut_queries(const Array& queries, long long limit);
// At most `bound` searches, shared out over the languages, then over the questions; the rest are omitted.
Fitted balance_queries(const Array& queries, long long bound, const std::vector<std::string>& languages);
// A search for each question in each wanted language that the plan left out, in the plan's own words.
Array language_queries(const Value& questions, const Array& queries, const std::vector<std::string>& languages, long long max_chars);
Value planning_readings(const Pages& pages);  // ReadingNote records, at most 32

// Text a search result is scored by: its title, or the words of its address when the title says nothing.
std::string scoring_anchor(const std::string& url, const std::string& title, const std::string& snippet);

// [research]: which sites a run may read, of those it finds.
class SourcePolicy {
public:
    explicit SourcePolicy(const Value& research);
    bool accept(const std::string& url);  // takes the site in when it may be read
    void include(const std::vector<std::string>& hosts);  // sites a citation led to; throws AiError research_contract
    std::optional<ai::Scope> scope() const;
    std::vector<std::string> hosts() const { return {hosts_.begin(), hosts_.end()}; }
    // Goes on with a run's sites; `seen` are those that its log and seeds explain.
    void restore(const std::vector<std::string>& hosts, const std::set<std::string>& seen);

private:
    ai::Scope scope_for(std::vector<std::string> hosts) const;
    std::set<std::string> allowed_, denied_, hosts_;
    bool configured_only_ = false;
    size_t most_ = 0;
    ai::Scope shape_;
};

}  // namespace ghn::research
