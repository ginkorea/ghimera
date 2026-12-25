// The records of a watch or mission run, when --records FILE asks for them: the run's log of every
// request, refusal, search and kept item (run_journal.hpp), and with [source_work] every page as it
// came, before it is worked on (source_work.hpp). A run that dies leaves its unfinished pages there,
// and the watch's next run works on those instead of asking the site again.
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "browser_log.hpp"
#include "fetch.hpp"
#include "json.hpp"
#include "run_journal.hpp"
#include "search_history.hpp"
#include "source_work.hpp"
#include "spec.hpp"
#include "state.hpp"

namespace ghn {

struct RecordsPolicy {
    JournalPolicy journal;
    json::Value tables = json::Value::object();  // the record settings, as every run's header keeps them
};
// A records file (schema ghimera.records/1), or a Python recipe, of which only the record tables count.
RecordsPolicy load_records_file(const std::string& path);
RecordsPolicy records_policy(const json::Value& file);

class RunLog : public BrowserLog {
public:
    RunLog(const RecordsPolicy& policy, const Spec& spec, const std::string& run_id, const std::string& egress, State& state);

    // Before each request. Throws when the log takes no more: a run that cannot be recorded stops.
    void check_open() const { journal_->check_open(); }
    void fetched(const std::string& url, const std::string& route, int status, long long bytes, double seconds);
    void failed(const std::string& url, const std::string& route, const std::string& why);
    void refused(const std::string& url, const std::string& reason, const std::string& detail) noexcept;
    void kept(const std::vector<json::Value>& items);
    void lost(const std::string& why) noexcept;  // a write failed: said in the receipt

    // Pages. `item` tells a page that holds an item from a list, which is out of date after a crash.
    bool begin_page(const std::string& site, const std::string& url, const std::vector<std::string>& content_types, bool item);
    std::optional<Response> saved(const std::string& url);  // from a run that died: no request is needed
    void keep_page(const std::string& url, const Response& response);
    void end_page(const std::string& url, const std::string& refused = "") noexcept;
    void end_site(const std::string& site) noexcept;

    // Readies a search to be logged. The lock is held until its answer is in when answers are kept.
    std::unique_lock<std::mutex> search_turn(SearchAsk& ask);

    // Ends the log and says how, for the run's receipt.
    json::Value finish(bool stopped, double seconds);

private:
    void enter(json::Value row) override;
    long long max_row_bytes() const override;
    struct Old {
        std::string run_id;
        std::unique_ptr<SourceWork> work;
        long long rows = 0;
    };
    void adopt(const RecordsPolicy& policy);
    void close_old(const std::string& url) noexcept;

    State& state_;
    std::string scope_;  // where the state names this watch's unfinished logs
    std::unique_ptr<RunJournal> journal_;
    std::unique_ptr<SourceWork> pages_;
    std::unique_ptr<SearchHistory> searches_;
    std::vector<Old> old_;
    std::map<std::string, std::pair<size_t, std::string>> waiting_;  // url: whose run, which operation
    struct Open {
        std::string id, site;
        bool working = false;
    };
    std::map<std::string, Open> open_;  // url
    json::Array documents_;
    std::set<std::string> documents_seen_;
    std::string lost_;
    long long reused_ = 0;
    int asked_ = 0;
    std::mutex mu_, search_mu_;
};

}  // namespace ghn
