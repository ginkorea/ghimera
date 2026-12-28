#pragma once

#include <atomic>
#include <set>

#include "copies.hpp"
#include "coverage.hpp"
#include "run_log.hpp"
#include "runner.hpp"
#include "search.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

// A wall seen on a rendered page. The host is already held and the refusal recorded.
class BlockedPage : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Python Ghimera's rule, plus how Japanese, Korean and Chinese pages say it.
inline bool asks_for_javascript(const std::string& body) {
    const auto text = ascii_lower(body);
    for (const char* sign : {"enable javascript", "javascript is required", "javascript is disabled", "requires javascript",
                             "turn on javascript", "javascriptを有効", "javascriptが無効", "자바스크립트를 활성화", "啟用javascript", "启用javascript"})
        if (text.find(sign) != std::string::npos) return true;
    return false;
}

// One run owns its budgets, evidence buffers and synchronization. Readers and
// abilities share the same context, including during checkpoint recovery.
struct Runner::GroundedPage {
    std::string site_id;
    std::string query;
    std::string citation_url;
    std::string provider;
};

struct Runner::RenderedPage {
    std::string html;
    json::Value evidence;
};

struct Runner::Run {
    struct AtprotoPreflight {
        std::mutex mu;
        bool accepted = false;
    };

    struct WorkerCalls {
        int answered = 0, failed = 0;
        double wait_seconds = 0, occupied_seconds = 0;
    };

    struct PublisherPhase {
        const char* kind;
        int limit;
        std::atomic<int> used{0};
        std::mutex mu;
        std::map<std::string, int> allowance;
        int promised = 0;
        std::string first_site, last_site;
        bool finished = false, deferred = false;

        PublisherPhase(const char* name, int maximum) : kind(name), limit(maximum) {}
        bool capped() const { return limit && used.load() >= limit; }
        json::Value checkpoint(const std::string& run_id, int attempts) const {
            auto value = json::Value::object();
            value.set("run_id", run_id);
            value.set("used", attempts);
            value.set("first_site", first_site);
            value.set("last_site", last_site);
            value.set("finished", finished);
            value.set("deferred", deferred);
            return value;
        }
    };

    Coverage coverage;
    const Spec& spec;
    std::string run_id, egress;
    std::mutex mu;
    std::map<std::string, json::Value> hosts;  // host -> HostReport
    std::vector<json::Value> refusals;
    json::Array media_pending;
    std::vector<json::Value> items;
    std::vector<RawBody> raw;
    const RawBody* grouped_origin = nullptr;
    int list_pages = 0, candidates = 0, skipped_known = 0, unchanged = 0;
    std::map<std::string, std::map<std::string, int>> sites;
    json::Value ranked_charts = json::Value::object();
    std::map<std::string, WorkerCalls> worker_calls;
    std::atomic<int> gateway_attempts{0};
    json::Array gateway_checks;
    std::map<std::pair<std::string, std::string>, AtprotoPreflight> atproto_stream_preflights;
    std::map<std::string, int> overridden;
    std::map<std::string, int> conversations;  // posts read, conversations, post items
    int emitted_new = 0, emitted_changed = 0;
    std::string newest;
    std::mutex flush_mu;
    std::mutex video_channel_mu;
    std::mutex owner_post_budget_mu;
    std::mutex copies_mu;  // held from the look for a main copy until the page is kept as one
    std::optional<CopyIndex> copies;
    int owner_post_attempts = -1;
    SearchUse search_use;
    std::set<std::string> undecided;  // hosts already named in the refusals as waiting for a decision
    struct ReferenceUse {
        std::set<std::string> parents;
        int queued = 0;
    };
    std::map<std::string, ReferenceUse> references;  // by site
    std::unique_ptr<RunLog> log;  // with --records
    BrowserLog* browser_log = nullptr;
    PublisherPhase discovery, articles;
    bool publisher_delivery_deferred = false;

    explicit Run(const Spec& s) : spec(s),
        discovery("publisher_discovery_run", s.publisher_articles && s.publisher_limits ? s.publisher_limits->max_discovery_requests : 0),
        articles("publisher_article_run", s.publisher_articles && s.publisher_limits ? s.publisher_limits->max_articles : 0) {}

    json::Value& host(const std::string& name) {
        auto it = hosts.find(name);
        if (it == hosts.end()) {
            json::Value h = json::Value::object();
            h.set("host", name);
            for (const char* k : {"requests", "not_modified", "throttled", "errors"}) h.set(k, 0);
            h.set("blocked", "");
            h.set("capped", false);
            h.set("last_status", 0);
            it = hosts.emplace(name, h).first;
        }
        return it->second;
    }
    void add(const std::string& name, const char* field, int n = 1) {
        std::lock_guard<std::mutex> g(mu);
        json::Value& h = host(name);
        h.set(field, json::Value(static_cast<long long>(h.integer(field) + n)));
    }
    void put(const std::string& name, const char* field, json::Value v) {
        std::lock_guard<std::mutex> g(mu);
        host(name).set(field, std::move(v));
    }
    void refuse(const std::string& url, const std::string& reason, const std::string& detail = "") {
        json::Value r = json::Value::object();
        r.set("url", url);
        r.set("host", url_host(url));
        r.set("reason", reason);
        r.set("detail", py_prefix(detail, 300));
        coverage.refuse(url, reason);
        if (log) log->refused(url, reason, detail);
        std::lock_guard<std::mutex> g(mu);
        refusals.push_back(r);
    }
    void await_decision(const std::string& url, const std::string& detail) {
        {
            std::lock_guard<std::mutex> g(mu);
            if (!undecided.insert(url_host(url)).second) return;
        }
        refuse(url, "terms_undecided", detail);
    }
    void count(const Site& site, const std::string& key, int n = 1) {
        std::lock_guard<std::mutex> g(mu);
        sites[site.site_id][key] += n;
    }
    AtprotoPreflight& atproto_stream_preflight(const std::string& url, const std::string& decision) {
        std::lock_guard<std::mutex> g(mu);
        return atproto_stream_preflights[{url, decision}];
    }
    json::Value call_worker(Worker& worker, const std::string& op, json::Value args, double timeout,
                            const std::function<bool()>& cancelled,
                            const std::function<bool(const std::string&)>& authorize = {},
                            const Worker::Resource& resource = {}) {
        Worker::Timing timing;
        const auto record = [&](bool answered) {
            std::lock_guard<std::mutex> lock(mu);
            auto& calls = worker_calls[op];
            if (answered) ++calls.answered;
            else ++calls.failed;
            calls.wait_seconds += timing.wait_seconds;
            calls.occupied_seconds += timing.occupied_seconds;
        };
        json::Value answer;
        try {
            answer = worker.call(op, std::move(args), timeout, cancelled, authorize, resource, &timing);
        } catch (...) {
            record(false);
            throw;
        }
        record(true);
        return answer;
    }
};

}  // namespace ghn
