#include "run_reports.hpp"

#include <algorithm>
#include <map>

#include "coverage.hpp"

namespace ghn::ops {
using json::Value;

namespace {
void add_report_counts(Value& current, const Value& earlier) {
    for (const auto& [key, count] : earlier.members()) {
        if (count.is_int()) {
            current.set(key, current.integer(key) + count.as_int());
        } else if (count.is_number()) {
            const auto* value = current.find(key);
            current.set(key, count.as_number() + (value ? value->as_number() : 0));
        } else if (count.is_object()) {
            if (!current.has(key)) current.set(key, Value::object());
            add_report_counts(*current.find(key), count);
        }
    }
}

}  // namespace

void merge_standing_report(Value& current, const Value& earlier) {
    merge_coverage(current, earlier);
    current.set("started_at", earlier.str("started_at"));
    current.set("newest_published_at",
                std::max(earlier.str("newest_published_at"), current.str("newest_published_at")));
    for (const auto* key :
         {"list_pages", "candidates", "skipped_known", "items_new", "items_changed", "items_unchanged"})
        current.set(key, current.integer(key) + earlier.integer(key));
    for (const auto* key : {"sites", "worker_calls", "robots_overridden", "native"}) {
        if (const auto* prior = earlier.find(key)) {
            if (auto* value = current.find(key))
                add_report_counts(*value, *prior);
            else
                current.set(key, *prior);
        }
    }
    if (const auto* prior = earlier.find("hosts")) {
        std::map<std::string, Value> hosts;
        for (const auto& host : prior->as_array())
            hosts.emplace(host.str("host"), host);
        if (auto* observed = current.find("hosts")) {
            for (auto& host : observed->as_array()) {
                const auto name = host.str("host");
                if (auto found = hosts.find(name); found != hosts.end()) {
                    const auto& earlier_host = found->second;
                    for (const auto* key : {"requests", "not_modified", "throttled", "errors"})
                        host.set(key, host.integer(key) + earlier_host.integer(key));
                    if (!host.integer("last_status")) host.set("last_status", earlier_host.integer("last_status"));
                    if (host.str("blocked").empty()) host.set("blocked", earlier_host.str("blocked"));
                    if (const auto* capped = earlier_host.find("capped"); capped && capped->as_bool())
                        host.set("capped", true);
                }
                hosts.insert_or_assign(name, std::move(host));
            }
        }
        auto merged = Value::array();
        for (auto& [name, host] : hosts)
            merged.push(std::move(host));
        current.set("hosts", std::move(merged));
    }
    for (const auto* key : {"refusals", "grounded", "media_pending"}) {
        if (const auto* prior = earlier.find(key)) {
            auto merged = *prior;
            if (auto* value = current.find(key))
                for (auto& item : value->as_array())
                    merged.push(std::move(item));
            current.set(key, std::move(merged));
        }
    }
    if (const auto* prior = earlier.find("ranked_charts")) {
        auto merged = *prior;
        if (auto* charts = current.find("ranked_charts"))
            for (auto& [site, chart] : charts->members())
                merged.set(site, std::move(chart));
        current.set("ranked_charts", std::move(merged));
    }
    // Publisher limits already resume from their own checkpoints.
    for (const auto* key : {"publisher_budget", "robots_decision"})
        if (const auto* prior = earlier.find(key); prior && !current.has(key)) current.set(key, *prior);
}

// The files of both parts of one mission run, since each part delivered its own.
Value add_feed(const Value& earlier, const Value& later) {
    const auto* before = earlier.find("feed");
    const auto* after = later.find("feed");
    if (!before || !after) return before ? *before : Value{};
    auto feed = *after;
    auto batches = Value::array();
    for (const auto* part : {before, after})
        if (const auto* rows = part->find("batches"))
            for (const auto& row : rows->as_array())
                batches.push(row);
    feed.set("written", before->integer("written") + after->integer("written"));
    feed.set("batches", std::move(batches));
    return feed;
}

}  // namespace ghn::ops
