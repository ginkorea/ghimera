#include "watch_files.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <map>

#include "item.hpp"
#include "sink.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

namespace {

// Marks a run whose items are already in this program's own delivery queue.
constexpr auto kOwnRun = "watch_files_run";

json::Value pick(const json::Value& from, std::initializer_list<const char*> names) {
    auto out = json::Value::object();
    for (const auto* name : names)
        if (const auto* value = from.find(name); value && !value->is_null()) out.set(name, *value);
    return out;
}

std::string text_of(const json::Value* block, const char* name) { return block ? block->str(name) : ""; }

void tally(json::Value& receipt, const std::vector<json::Value>& items) {
    long long fresh = 0, changed = 0;
    auto newest = std::string{};
    for (const auto& item : items) {
        ++(item.str("change") == "new" ? fresh : changed);
        newest = std::max(newest, item.str("published_at"));
    }
    receipt.set("items_new", fresh);
    receipt.set("items_changed", changed);
    receipt.set("newest_published_at", newest);
}

// False when the name is taken by other bytes; a replay finds its own.
bool write_once(const std::string& path, const std::string& data) {
    return create_exclusive(path, data, 0600) || read_file(path) == data;
}

}  // namespace

std::string watch_line(const json::Value& value) {
    json::DumpOptions options;
    options.sort_keys = true;
    return json::dump(value, options);
}

json::Value watch_item_of(const json::Value& item) {
    const auto* watch = item.find("watch");
    const auto* provider = item.find("provider_record");
    const auto* http = provider ? provider->find("http") : nullptr;
    const auto* provenance = item.find("provenance");
    auto out = pick(item, {"item_id", "version", "record_source", "url", "title", "published_at"});
    out.set("schema", "ghimera.watch-item/1");
    for (const char* name : {"change", "watch_id", "spec_sha256", "site_id", "item_kind", "final_url", "link_text", "published_raw",
                             "content_type", "content_sha256", "body_sha256", "extraction", "egress", "robots_reason", "content_signal"})
        out.set(name, text_of(watch, name));
    const auto or_default = [&](const char* name, const char* fallback) {
        const auto value = text_of(watch, name);
        out.set(name, value.empty() ? fallback : value);
    };
    or_default("published_precision", "none");
    or_default("language_source", "undetermined");
    out.set("author", text_of(item.find("author"), "name"));
    out.set("body", item.str("text"));
    out.set("language", item.str("language").empty() ? "und" : item.str("language"));
    const auto* links = watch ? watch->find("links") : nullptr;
    out.set("links", links ? *links : json::Value::array());
    out.set("fetched_at", text_of(provenance, "fetched_at"));
    out.set("http_status", watch ? watch->integer("http_status") : 0);
    out.set("etag", text_of(http, "etag"));
    out.set("last_modified", text_of(http, "last_modified"));
    out.set("robots", starts_with(text_of(provenance, "robots"), "robots_override:") ? "overridden" : "allowed");
    const auto carry = [&](const char* name, const json::Value* block, const char* from) {
        if (const auto value = text_of(block, from); !value.empty()) out.set(name, value);
    };
    carry("event_start", item.find("event"), "start");
    carry("event_end", item.find("event"), "end");
    carry("organiser", item.find("event"), "organiser");
    carry("grounded_from", item.find("grounding"), "from_site");
    carry("grounding_query", item.find("grounding"), "query");
    carry("citation_url", item.find("grounding"), "citation_url");
    carry("grounding_provider", item.find("grounding"), "provider");
    if (const auto* index = provider ? provider->find("index_discovery") : nullptr) out.set("index_discovery", *index);
    return out;
}

json::Value external_item_of(const json::Value& old, const Spec& spec, const std::string& run_id, const Gate& gate) {
    if (old.str("schema") != "ghimera.watch-item/1") throw std::invalid_argument("not a ghimera.watch-item/1 item");
    const auto site = std::find_if(spec.sites.begin(), spec.sites.end(), [&](const Site& one) { return one.site_id == old.str("site_id"); });
    auto item = pick(old, {"record_source", "item_id", "version", "url", "title", "published_at"});
    item.set("schema", item_schema());
    item.set("text", old.str("body"));
    item.set("language", old.str("language") == "und" ? "" : old.str("language"));
    if (!old.str("author").empty()) {
        auto author = json::Value::object();
        author.set("name", old.str("author"));
        item.set("author", std::move(author));
    }
    auto community = json::Value::object();
    community.set("id", old.str("site_id"));
    community.set("kind", "outlet");
    item.set("community", std::move(community));

    auto provenance = json::Value::object();
    provenance.set("collector", kCollector);
    provenance.set("version", kVersion);
    provenance.set("fetched_at", old.str("fetched_at"));
    provenance.set("user_agent", "impersonate:" + spec.impersonation_profile);
    provenance.set("rate", json::Value((site == spec.sites.end() ? spec.pace : site->pace.value_or(spec.pace)).rate()));
    const auto reason = old.str("robots_reason");
    provenance.set("robots", old.str("robots") != "overridden" ? "allowed" :
        starts_with(reason, "robots_override:") && !gate.override_label.empty() ? gate.override_label :
        recipe_override_label(site == spec.sites.end() ? "" : site->robots.decided_by));
    provenance.set("terms_decision_id", gate.decision->id);
    item.set("provenance", std::move(provenance));

    auto http = json::Value::object();
    http.set("status", old.integer("http_status"));
    http.set("request_url", old.str("url"));
    for (const char* name : {"content_type", "etag", "last_modified", "final_url"}) http.set(name, old.str(name));
    auto raw = json::Value::object();
    raw.set("sha256", old.str("body_sha256"));
    auto provider = json::Value::object();
    provider.set("http", std::move(http));
    provider.set("raw", std::move(raw));
    if (const auto* index = old.find("index_discovery"); index && index->is_object()) provider.set("index_discovery", *index);
    provider.set("taken_over_from", old.str("schema"));
    item.set("provider_record", std::move(provider));

    auto watch = pick(old, {"watch_id", "spec_sha256", "site_id", "item_kind", "change", "final_url", "http_status", "content_type",
                            "content_sha256", "body_sha256", "extraction", "language_source", "published_raw", "published_precision",
                            "link_text", "links", "egress", "robots_reason", "content_signal"});
    watch.set("run_id", run_id);
    watch.set("impersonation", spec.impersonation_profile);
    item.set("watch", std::move(watch));
    const auto block = [&](const char* name, std::initializer_list<std::pair<const char*, const char*>> fields) {
        auto value = json::Value::object();
        for (const auto& [to, from] : fields)
            if (!old.str(from).empty()) value.set(to, old.str(from));
        if (value.size()) item.set(name, std::move(value));
    };
    block("event", {{"start", "event_start"}, {"end", "event_end"}, {"organiser", "organiser"}});
    block("grounding", {{"from_site", "grounded_from"}, {"query", "grounding_query"},
                        {"citation_url", "citation_url"}, {"provider", "grounding_provider"}});
    return item;
}

json::Value watch_receipt_of(const json::Value& receipt) {
    auto out = pick(receipt, {"schema", "run_id", "watch_id", "spec_sha256", "record_source", "egress", "started_at", "finished_at",
                              "list_pages", "candidates", "skipped_known", "items_new", "items_changed", "items_unchanged",
                              "newest_published_at", "sites", "items_file", "robots_decision", "robots_overridden"});
    if (!out.has("items_file")) out.set("items_file", "");
    const auto rows = [&](const char* name, bool always, std::initializer_list<const char*> fields) {
        const auto* from = receipt.find(name);
        if (!from && !always) return;
        auto kept = json::Value::array();
        if (from) for (const auto& row : from->as_array()) kept.push(pick(row, fields));
        out.set(name, std::move(kept));
    };
    rows("hosts", true, {"host", "requests", "not_modified", "throttled", "errors", "blocked", "capped", "last_status"});
    rows("refusals", true, {"url", "host", "reason", "detail"});
    rows("grounded", false, {"site_id", "query", "trigger", "leads", "hosts", "pages", "refused"});
    return out;
}

WatchFiles::WatchFiles(const std::string& root) {
    struct stat info {};
    if (::lstat(root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::getuid())
        throw std::runtime_error("watch output " + root + " must be a real directory owned by this user");
    root_ = std::filesystem::canonical(root).string();
}

json::Value WatchFiles::deliver(State& state, const std::string& watch) const {
    const auto pending = state.archive_delivery(watch);
    if (!pending) return {};
    if (pending->spool_root != root_)
        throw std::runtime_error("items of " + watch + " wait for the folder " + pending->spool_root + ", not " + root_);
    auto receipt = json::parse(pending->receipt);
    if (receipt.str("watch_id") != watch || receipt.str("run_id") != pending->run_id)
        throw std::runtime_error("the waiting receipt of " + watch + " does not match its run");
    std::string lines;
    std::vector<json::Value> items;
    state.each_archive_item(watch, pending->run_id, [&](long long, const std::string& payload) {
        auto item = json::parse(payload);
        if (item.str("watch_id") != watch || item.str("record_source") != receipt.str("record_source") ||
            item.str("spec_sha256") != receipt.str("spec_sha256"))
            throw std::runtime_error("the waiting items of " + watch + " do not match its run");
        item.erase("body");
        items.push_back(std::move(item));
        lines += payload + "\n";
    });
    if (!pending->complete) {
        auto finished = receipt.str("started_at");
        if (!items.empty()) finished = std::max_element(items.begin(), items.end(), [](const auto& a, const auto& b) {
            return a.str("fetched_at") < b.str("fetched_at");
        })->str("fetched_at");
        receipt.set("finished_at", finished);
        tally(receipt, items);
        auto refusal = json::Value::object();
        refusal.set("url", "");
        refusal.set("host", "");
        refusal.set("reason", "interrupted_archive_run");
        refusal.set("detail", "Recovered records staged before the run ended.");
        receipt.set("refusals", json::Array{refusal});
        state.complete_archive_delivery(watch, pending->run_id, watch_line(receipt));
    }
    const auto started = parse_instant(receipt.str("started_at"));
    if (!started) throw std::runtime_error("the waiting receipt of " + watch + " has no start time");
    const auto folder = receipt.str("record_source") + "/" + replace_all(utc_day(*started), "-", "/");
    auto current = root_;
    for (const auto& part : split(folder, '/')) {
        current += "/" + part;
        struct stat info {};
        if (::lstat(current.c_str(), &info) == 0 && !S_ISDIR(info.st_mode)) throw std::runtime_error(current + " is not a real directory");
    }
    make_dirs(current, 0700);
    // Python stops when a run id is used twice for different results; the second one gets a number here.
    for (int copy = 1;; ++copy) {
        const auto stem = folder + "/" + watch + "." + pending->run_id + (copy > 1 ? "-" + std::to_string(copy) : "");
        receipt.set("items_file", lines.empty() ? "" : stem + ".items.jsonl");
        if (!lines.empty() && !write_once(root_ + "/" + stem + ".items.jsonl", lines)) continue;
        if (write_once(root_ + "/" + stem + ".receipt.json", watch_line(receipt) + "\n")) break;
    }
    state.settle_archive_delivery(watch, pending->run_id);
    return receipt;
}

WatchFileRun::WatchFileRun(const WatchFiles& files, State& state, const Spec& spec, std::string run_id, const std::string& egress)
    : files_(files), state_(state), watch_(spec.watch_id), run_id_(std::move(run_id)) {
    if (const auto pending = state.archive_delivery(watch_); pending && pending->run_id == run_id_) {
        started_at_ = json::parse(pending->receipt).str("started_at");  // the same run, after a restart
        state.complete_archive_delivery(watch_, run_id_, pending->receipt, false);
        return;
    }
    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.watch-run/1");
    receipt.set("run_id", run_id_);
    receipt.set("watch_id", watch_);
    receipt.set("spec_sha256", spec.digest);
    receipt.set("record_source", spec.record_source);
    receipt.set("egress", egress);
    started_at_ = utc_iso(now_seconds());
    for (const char* name : {"started_at", "finished_at"}) receipt.set(name, started_at_);
    for (const char* name : {"list_pages", "candidates", "skipped_known", "items_new", "items_changed", "items_unchanged"})
        receipt.set(name, 0);
    receipt.set("newest_published_at", "");
    receipt.set("sites", json::Value::object());
    state.transaction([&] {
        state.start_archive_delivery(watch_, run_id_, files.root(), watch_line(watch_receipt_of(receipt)));
        state.control_set(kOwnRun, watch_, run_id_);
    });
}

void WatchFileRun::stage(const json::Value& item) {
    const auto line = watch_item_of(item);
    if (line.str("change") != "withdrawn") state_.stage_archive_item(watch_, run_id_, watch_line(line));
}

json::Value WatchFileRun::finish(const json::Value& receipt, bool later) {
    auto kept = watch_receipt_of(receipt);
    kept.set("started_at", started_at_);
    std::vector<json::Value> items;
    state_.each_archive_item(watch_, run_id_, [&](long long, const std::string& payload) {
        items.push_back(pick(json::parse(payload), {"change", "published_at"}));
    });
    tally(kept, items);
    state_.complete_archive_delivery(watch_, run_id_, watch_line(kept));
    return later ? json::Value() : files_.deliver(state_, watch_);
}

json::Value take_over_archive(State& state, const Spec& spec, const Decisions& decisions, bool files,
                              const std::function<void(const json::Value&)>& stage) {
    const auto pending = state.archive_delivery(spec.watch_id);
    if (!pending || state.control_get(kOwnRun, spec.watch_id) == pending->run_id) return {};
    std::map<std::string, long long> refused;
    std::vector<std::pair<long long, std::string>> rows;
    state.each_archive_item(spec.watch_id, pending->run_id, [&](long long id, const std::string& payload) { rows.emplace_back(id, payload); });
    if (rows.empty()) {
        if (!files) state.settle_archive_delivery(spec.watch_id, pending->run_id);
        return {};
    }
    long long delivered = 0;
    const auto deliver = [&](long long id, const std::string& payload) {
        try {
            const auto old = json::parse(payload);
            const auto site = std::find_if(spec.sites.begin(), spec.sites.end(), [&](const Site& one) { return one.site_id == old.str("site_id"); });
            const auto gate = decisions.gate(old.str("record_source"), url_host(old.str("url")),
                                             site == spec.sites.end() ? "" : site->terms_decision);
            if (!gate.ok) { ++refused[gate.code]; return; }
            stage(external_item_of(old, spec, pending->run_id, gate));
            if (!files) state.drop_archive_item(id);
            ++delivered;
        } catch (const SinkRefused& e) {
            ++refused[e.code()];
        } catch (const std::exception&) {
            ++refused["unreadable_item"];
        }
    };
    state.transaction([&] {
        for (const auto& [id, payload] : rows) deliver(id, payload);
        if (files) state.control_set(kOwnRun, spec.watch_id, pending->run_id);
    });
    if (!files && refused.empty()) state.settle_archive_delivery(spec.watch_id, pending->run_id);
    auto report = json::Value::object();
    report.set("run_id", pending->run_id);
    report.set("delivered", delivered);
    if (!refused.empty()) {
        auto counts = json::Value::object();
        for (const auto& [reason, count] : refused) counts.set(reason, count);
        report.set("refused", std::move(counts));
    }
    return report;
}

}  // namespace ghn
