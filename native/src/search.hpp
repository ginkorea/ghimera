// Search engines the collector asks directly (--search FILE): a SearXNG server, a private onion index, a
// tool on an MCP server, Gemini with Google Search, and the store of pages kept in earlier runs.
// One engine, several in order, or all at once.
// An answer is a lead and nothing more: the page behind it is read under the ordinary rules.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "service.hpp"
#include "state.hpp"

namespace ghn {

namespace corpus { struct Library; }

struct SearchHit {
    std::string url, title, snippet;
    json::Value index;     // what a private onion index or the store of kept pages says about its entry, else null
    std::string provider;  // who answered
};

class SearchLog;

struct SearchAsk {
    std::string text, language;  // no language: the engine's own setting
    int results = 10;            // asked of each engine
    double timeout_seconds = 300;
    long long max_bytes = 8 << 20;
    double now = 0;
    std::function<bool()> cancelled;
    SearchLog* log = nullptr;  // told of every call to an engine
    std::string* received = nullptr;  // for an engine on this machine: its answer as the log keeps it
};

class SearchEngine {
public:
    virtual ~SearchEngine() = default;
    virtual std::string identity() const = 0;
    virtual const ServicePolicy& service() const = 0;
    virtual bool supports_open_web() const { return true; }
    // For an engine that is a store of kept pages: which one, in which state (a QueryCorpusBinding).
    virtual json::Value binding(const std::string& question) const { return {}; }
    // Throws ServiceError when the engine did not search; an empty list means that it found nothing.
    virtual std::vector<SearchHit> ask(ServiceWire& wire, const SearchAsk& ask) const = 0;
};

struct SearchProvider {
    std::string id, identity;
    std::shared_ptr<const SearchEngine> engine;
    bool open_web = true, onion = true;  // the kinds of address taken from its answers
    int max_results = 0, consecutive_failure_limit = 0, calls_per_day = 0;  // 0: no limit of its own
    double timeout_seconds = 300;
    long long max_response_bytes = 8 << 20;
};

struct SearchAnswer {
    std::string body{};       // as received, for an engine with several exchanges the last one
    long long bytes = 0;      // over all of them
    double seconds = 0;
    std::vector<SearchHit> hits{};
    std::string refused;      // why there are none, when the engine did not search
    bool cancelled = false, sent = true;
};

class SearchLog {
public:
    virtual ~SearchLog() = default;
    virtual bool one_at_a_time() const = 0;
    // Before each call. Hits that are already on record come back in place of a call.
    virtual std::optional<std::vector<SearchHit>> before(const SearchProvider& provider, int place, const SearchAsk& ask) = 0;
    virtual void after(const SearchProvider& provider, const SearchAsk& ask, const SearchAnswer& answer) = 0;
    virtual json::Value reserved() const { return {}; }  // the QueryReservation of the call that is made now
};

struct SearchPlan {
    std::vector<SearchProvider> providers;
    bool fanout = false, cold_start_fanout = false;
    int provider_concurrency = 1, stagnation_window = 2, min_new_documents = 1, min_new_answers = 1, max_strategy_changes = 0;
    int calls_per_day = 0;  // over all providers
    std::optional<RetryPolicy> retry;
};

using KeptPages = std::shared_ptr<corpus::Library>;  // the store given with --store, if any
SearchPlan search_plan(const json::Value& raw, const std::string& tor_proxy = "", const KeptPages& store = {});
SearchPlan load_search_file(const std::string& path, const std::string& tor_proxy = "", const KeptPages& store = {});

// What one run asked for, by provider id.
struct SearchUse {
    struct Provider {
        int calls = 0, failed = 0, answers = 0, failures_in_a_row = 0;
        std::string held;  // daily_limit | circuit_open
    };
    std::mutex mu;
    std::map<std::string, Provider> providers;
};

struct SearchResult {
    std::vector<SearchHit> hits;
    std::string refused, detail;  // search_limit | search_failed, when no engine searched
};

class Searcher {
public:
    Searcher(SearchPlan plan, ServiceWire& wire, std::function<void(double)> sleep = {});
    // `progress` names a standing question, whose engines change places when answers dry up.
    SearchResult find(const SearchAsk& ask, State& state, SearchUse& use, const std::string& progress = "") const;
    void learned(State& state, const std::string& progress, int new_documents, int new_answers = 0) const;
    json::Value receipt(State& state, SearchUse& use, double now) const;
    std::vector<std::string> missing_credentials() const;  // names of environment variables, never values

private:
    struct Attempt;
    Attempt attempt(const SearchProvider& provider, int place, const SearchAsk& ask, State& state, SearchUse& use) const;
    bool reserve(const SearchProvider& provider, State& state, double now) const;

    SearchPlan plan_;
    ServiceWire& wire_;
    std::function<void(double)> sleep_;
};

}  // namespace ghn
