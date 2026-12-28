#include "run_reports.hpp"

#include <algorithm>
#include <map>

#include "coverage.hpp"
#include "gzip_stream.hpp"
#include "record_shapes.hpp"
#include "sink.hpp"
#include "util.hpp"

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

constexpr size_t max_packed_report = 64 * 1024 * 1024;

std::string seal_acquisition(const Value& receipt) {
    auto bytes = json::dump(receipt);
    // Bound the expansion of a compressed checkpoint, including on a restored database.
    const auto digest = sha256_hex(bytes);
    if (bytes.size() > max_packed_report) return digest + "J" + bytes;
    return digest + "G" + record::pack(gzip_deterministic(bytes));
}

Value read_acquisition(const std::string& stored, const std::string& run_id) {
    if (stored.size() <= 64) throw std::runtime_error("missing acquisition checkpoint");
    std::string bytes;
    if (stored[64] == 'G') {
        GzipReader reader(max_packed_report);
        reader.accept(record::unpack(stored.substr(65)), [&](std::string_view chunk) { bytes.append(chunk); });
        reader.finish();
    } else if (stored[64] == 'J') {
        bytes = stored.substr(65);
    } else {
        throw std::runtime_error("unknown acquisition checkpoint");
    }
    if (sha256_hex(bytes) != stored.substr(0, 64)) throw std::runtime_error("invalid acquisition checkpoint");
    auto receipt = json::parse(bytes);
    if (receipt.str("schema") != "ghimera.watch-run/1" || receipt.str("run_id") != run_id || receipt.has("feed"))
        throw std::runtime_error("wrong acquisition checkpoint");
    return receipt;
}

void attach_delivery_receipts(State& state, const std::string& run_id, Value& receipt) {
    state.control_erase(acquisition_kind, run_id);
    const auto kind = standing_delivery_receipts(run_id);
    auto batches = Value::array();
    long long written = 0;
    std::string after;
    for (;;) {
        const auto page = state.control_list(kind, after, 128);
        for (const auto& [key, bytes] : page) {
            after = key;
            auto batch = json::parse(bytes);
            written += batch.integer("written");
            batches.push(std::move(batch));
        }
        if (page.size() < 128) break;
    }
    if (!batches.size()) return;
    auto feed = receipt.has("feed") ? *receipt.find("feed") : Value::object();
    // Include failures and checkpoints saved by older collectors.
    if (const auto* current = feed.find("batches"))
        for (const auto& batch : current->as_array())
            batches.push(batch);
    feed.set("written", written + feed.integer("written"));
    feed.set("batches", std::move(batches));
    receipt.set("feed", std::move(feed));
    state.control_clear(kind);
}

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
                    for (const auto* key : {"requests", "robots_requests", "not_modified", "throttled", "errors"})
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
