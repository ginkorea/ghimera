// Pages of a question's run through the collector's own runner, so decisions, robots.txt, pacing, blocks and the
// reader are the same as for any watch. A site that blocks the collector is left alone. Every request is a row of
// the run's log, and a page brings with it how it was come by: route, session, browser, kept original.
#pragma once
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "collect.hpp"
#include "language.hpp"
#include "runner.hpp"
#include "source_versions.hpp"

namespace ghn::ai {

// What a recipe's [document_extraction] says beside the limits of the reader.
struct DocumentRules {
    LanguageRules languages;
    std::string sha256;  // of the table, which the evidence of a file then names
};

class RunnerPages : public PageSource {
public:
    struct Settings {
        std::string record_source = "web_news";
        json::Value extraction = json::Value::object(), pace = json::Value::object(), robots = json::Value::object();  // as in a ghimera.watch/2 file
        json::Value watch = json::Value::object();  // more of the file's own settings
        std::string user_agent;  // what every request says it comes from, in the owner's own words; empty: the profile's
        json::Value robots_override = json::Value::object();  // for these hosts alone, whose rules someone decided not to follow
        std::vector<std::string> overridden_hosts;
        std::string robots_note;  // what the run's log says each time
        std::map<std::string, json::Value> profiles;  // by host: where its pages hold the title, text, author and date
        std::map<std::string, Site> readers;  // validated once, also used for replay
        bool profiles_only = false;  // a page without its host's own text is refused, not read by the general rules
        std::string extraction_sha256;  // the digest of a whole [extraction], which a page's evidence then names
        std::optional<DocumentRules> documents;
        json::Value feeds, transport;              // SourceFeedConfig and TransportConfig records, or null
        std::vector<json::Value> sessions;         // SourceSessionPolicy records, each with its bound credentials
        SourceVersions* versions = nullptr;        // [source_refresh]
        long long max_row_bytes = 1LL << 40;       // the most that one row of the run's log may hold
        double timeout_seconds = 40;
        std::string impersonation_profile = "chrome145";
    };
    RunnerPages(Transport& net, State& state, Pacer& pacer, const Decisions& decisions, RunnerOptions options, Settings settings);
    KeptPage fetch(const std::string& url, const Scope& scope, StepLog& log, RunSpend& spend) override;
    void read(KeptPage& page) override;
    int discovery_depth(const std::string& url) const override;
    // A picture of a page, under the same decisions, robots.txt and pacing. Throws AiError.
    Response picture(const std::string& url, const Scope& scope, long long max_bytes, StepLog& log, RunSpend& spend);

private:
    class Asking;
    struct Item {
        json::Value item, refusal;  // one of them
        Response response;
    };
    Spec spec(const std::string& url, const Scope& scope, long long max_bytes, std::string& run_id, StepLog* log = nullptr);
    bool attended(const std::string& url) const;
    std::string route_of(const std::string& host) const;
    std::string turn(const std::string& from, const Response& response, const Scope& scope) const;
    Item read_again(const KeptPage& page);
    void read_html(KeptPage& page, const Item& found);

    Transport& net_;
    State& state_;
    Pacer& pacer_;
    const Decisions& decisions_;
    RunnerOptions options_;
    Settings settings_;
    std::mutex mu_;
    std::map<std::string,json::Value> api_walks_;  // one question, keyed by approved endpoint
    std::multimap<std::string, Item> read_;  // by address and digest
    long long runs_ = 0;
};

// How a recipe (chimera.config/1) has pages read, and how it treats the sites. Throws SpecError when this program's
// reader or its pacing does not take a setting.
RunnerPages::Settings page_settings(const json::Value& recipe);

// Fills a page from what `Documents::read` gave.
void take_document(KeptPage& page, const json::Value& read, const std::string& language, const DocumentRules* rules);

}  // namespace ghn::ai
