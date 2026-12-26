// Collecting pages for a question: starts from given addresses, follows the most promising links
// first within a depth and host limit, has every page read and graded, and stops by itself when
// nothing new turns up or the judge finds the pages enough. No grade ever drops a page.
#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "ai_role.hpp"
#include "copies.hpp"
#include "judgment.hpp"
#include "model_log.hpp"
#include "references.hpp"
#include "run_steps.hpp"
#include "scoring.hpp"
#include "service.hpp"
#include "source_work.hpp"

namespace ghn::ai {

// Pages in progress at the same time, and how many may be at one stage ([execution]).
struct Execution {
    long long active_sources = 1, extraction_workers = 1, scoring_workers = 1, judge_workers = 1;
    json::Value record;
};
Execution read_execution(const json::Value& raw, const std::string& where = "execution");
SamePage read_dedup(const json::Value& raw, const std::string& where = "dedup");

struct CollectRules {
    long long grade_interval = 0;     // fetches between two looks at whether the pages are enough
    double grade_threshold = 0;       // how sure the judge must be to stop the run
    long long saturation_window = 0;  // pages fetched, of which
    long long saturation_min_new = 0; // at least so many are new, or the run stops
    long long max_links_per_page = 0;
    double min_link_score = 0;
    RetryPolicy model_retry;
    std::optional<Execution> execution;
    std::optional<JudgmentRules> judgment;
    std::optional<SamePage> dedup;
    std::optional<ReferenceRules> references;
    json::Value research;  // the recipe's [research], whose site rules hold for citations, or null
    json::Value record;
};
// Takes these settings out of a recipe's table; what else is in it is the caller's to read or refuse.
CollectRules read_collect(strict::Model& recipe);
// What holds only together: the passages a judge is shown fit its context and come from scored passages.
// What the log says of a page that is `main` over again (null when it is not), and of one that changed since `before`.
json::Value copy_evidence(const KeptPage& main, const KeptPage& page, const SamePage& rules);
json::Value change_evidence(const KeptPage& before, const KeptPage& now, const SamePage& rules);
void check_together(const CollectRules& rules, const ModelService& judge, const std::optional<ScoringRules>& scoring);

// Where pages come from. Both throw PageRefused, which is about this page only.
class PageSource {
public:
    virtual ~PageSource() = default;
    // Gets the page: address, bytes and digest. Its requests are logged and counted here.
    virtual KeptPage fetch(const std::string& url, const Scope& scope, StepLog& log, RunSpend& spend) = 0;
    virtual void read(KeptPage& page) = 0;  // its text, links and `parse`
    virtual bool within_depth(const std::string&, long long) const { return true; }
    virtual bool owns(const std::string&) const { return false; }  // an address of its own, which no scope is asked about
};

// What a run does with a page beside keeping it: its graph, and the AI jobs on that. An AiError costs the page;
// RunStops, or a graph that cannot be written, ends the run.
class PageUse {
public:
    virtual ~PageUse() = default;
    virtual void read(const KeptPage&) {}                                   // its text is there, nothing is judged yet
    virtual void kept(const KeptPage&) {}                                   // judged and kept
    virtual void leads(const KeptPage&, const std::string& /*address*/) {}  // the address was put in the queue
};

class Collection {
public:
    struct Ports {
        PageSource& source;
        PageScorer& scorer;
        AiRole& judge;
        StepLog& log;
        ModelLog* models = nullptr;   // writes the judge's calls down
        SourceWork* work = nullptr;   // keeps each page from its request to its end
        PageUse* use = nullptr;
    };
    struct Options {
        std::function<double()> clock;       // seconds, for how long things took
        std::function<void(double)> sleep;   // between tries of a busy model
        std::function<bool()> cancelled;     // ends the run as "cancelled", to be gone on with later
        CopyIndex* copies = nullptr;         // needed with rules.dedup
        std::function<std::string(const KeptPage&)> keep_unread;  // keeps the bytes of a page that could not be read; its name
        std::function<void(KeptPage&)> judged;      // what is still to be read of a page once it is judged, like its pictures
        std::function<void(const KeptPage&)> kept;  // a page was kept, or a kept page was found at one more address
        std::function<void()> progressed;           // after each page, when state() is worth saving
        bool tells_acquired = false;                // a row says that a page is kept in `work`, before it is read
    };
    Collection(CollectRules rules, Question question, Ports ports, Options options);
    ~Collection();

    // `fetch_limit` 0 only finishes pages that an earlier process had received.
    // Reads pages until a stop: frontier_empty, saturated, goal_satisfied, failed, round_limit or
    // cancelled. A later call goes on where this one stopped, with the same log and counts.
    std::string collect(const Scope& scope, const std::vector<std::string>& seeds, std::optional<long long> fetch_limit = {}, bool allow_grade = true);

    // The same in rounds of so many pages. As many rounds in a row that keep nothing new end it as saturated.
    std::string collect_rounds(const Scope& scope, const std::vector<std::string>& seeds, long long pages_per_round, long long saturation_rounds);

    // Reads files of the owner's (LocalSourceRequest records, whose addresses the page source owns) as pages of the run, before
    // it searches. Their links are not followed. A file that cannot be read costs itself only. "imported", "failed" or "cancelled".
    std::string import_local(const std::vector<json::Value>& requests);

    std::vector<std::shared_ptr<const KeptPage>> pages() const;  // in the order they were kept
    RunSpend& spend() { return spend_; }
    const std::string& failure() const { return failure_; }  // why the run failed
    std::vector<std::string> followed_leads() const;
    const std::vector<std::string> reference_hosts() const;
    long long reference_hops(const std::string& url) const;
    std::optional<std::string> reference_origin(const std::string& url) const;
    bool claim_cited_by(const KeptPage& page);  // once for each page, and not beyond the hops allowed
    // Puts an address that cites, or is cited by, a kept page in the queue, when the rules let it.
    bool follow(const KeptPage& page, const json::Value& reference, double score, const Scope& scope, long long hops, const std::optional<std::string>& origin);
    std::vector<PageLink> score(const KeptPage& page, std::vector<PageLink> links);  // links that a search says cite the page
    void ask_about(json::Value questions) { questions_ = std::move(questions); }  // [{"id", "text"}], for the judge

    // The shape of the Python core's SessionState. A page in progress is in it as not yet read.
    json::Value state() const;
    // Goes on with a run: its state, the pages it had kept, and its log (the one given in Ports).
    // `since`: how many rows the log had when the state was saved, when it may hold more by now.
    void restore(const json::Value& state, const std::vector<KeptPage>& pages, std::optional<long long> since = {});
    json::Value receipt(const std::string& stop) const;

private:
    using Stop = std::optional<std::string>;
    using Place = std::tuple<double, std::string, long long>;  // lowest first, address, links followed to it
    struct Slots;
    struct Reading {
        PageReading verdict;
        Disposition word;
        std::string kept_because;
    };
    std::string serial(const Scope& scope, std::optional<long long> limit, bool grade);
    std::string parallel(const Scope& scope, std::optional<long long> limit, bool grade);
    std::optional<Place> next();
    void queue(double priority, const std::string& url, long long depth, const Scope& scope);
    json::Value request(const std::string& url, long long depth, const Scope& scope) const;
    void adopt(const KeptPage& page);
    void catch_up();
    KeptPage fetch(const std::string& url, const Scope& scope, long long depth);
    bool saturated();
    Stop source(const Scope& scope, const Place& place);
    std::optional<KeptPage> page(const Scope& scope, const std::string& url, long long depth);
    Reading look(const KeptPage& page, const std::string& url, bool second);
    PageReading ask(const KeptPage& page, const std::string& url, bool second, const json::Value* passages);
    std::string judge_input(const KeptPage& page, bool second, const json::Value* passages) const;
    std::shared_ptr<const KeptPage> keep(KeptPage page, const std::string& url);
    Stop grade(const std::vector<std::shared_ptr<const KeptPage>>& pages, long long fetches);
    void still_wanted() const;

    CollectRules rules_;
    Question question_;
    Ports ports_;
    Options options_;
    RunSpend spend_;
    std::unique_ptr<Slots> slots_;
    double started_ = 0;

    mutable std::mutex mu_;  // guards what follows
    std::vector<Place> frontier_;  // a heap
    std::map<std::string, Place> busy_;
    std::set<std::string> visited_;
    std::vector<std::shared_ptr<const KeptPage>> pages_;
    std::map<std::string, size_t> held_;  // sha256
    long long window_start_ = 0, window_new_ = 0, last_grade_ = 0;
    std::vector<std::string> followed_;
    // Addresses that citations led to have a scope of their own.
    struct Cited {
        Scope scope;
        long long hops = 0;
        std::string origin;
    };
    std::map<std::string, Cited> cited_;
    ReferenceBook references_;
    std::vector<json::Value> revisions_;                      // the last text seen at each address, with [dedup]
    // With `work`: the operation of each page in progress, and each queued page as it was first asked for. The sites
    // of a run grow from round to round, and a queued page keeps those of the day it was queued.
    std::map<std::string, std::string> working_;
    std::map<std::pair<std::string, long long>, json::Value> wished_;
    std::map<std::string, json::Value> own_;  // the owner's files by address, as they were asked for
    std::set<std::string> imported_;          // and those that are done with
    std::set<std::string> received_;  // pages of an earlier process that came and were not finished: next, and at no cost
    std::string failure_;
    std::atomic<bool> halting_ = false;
    json::Value questions_ = json::Value::array();
};

}  // namespace ghn::ai
