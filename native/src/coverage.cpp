#include "delegated_evidence.hpp"
#include "coverage.hpp"

#include <algorithm>
#include <set>

#include "html.hpp"
#include "dynamic.hpp"
#include "discovery_links.hpp"
#include "site_discovery.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {
using ai::fields;
using json::Value;

constexpr size_t max_rows = 256;
constexpr size_t max_related = 8;

std::string key_of(const std::string& url) {
    return sha256_hex(url_defrag(url));
}

bool flag(const Value& value, const char* key) {
    const auto* field = value.find(key);
    return field && field->is_bool() && field->as_bool();
}

// Only machine codes cross this boundary. In particular, never copy refusal details.
std::string code_of(const std::string& code) {
    if (code.empty() || code.size() > 64 ||
        code.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
        return "unclassified";
    return code;
}

std::string category(const std::string& code) {
    if (code == "content_type_unwanted" || code == "binary_document" || code.starts_with("unsupported"))
        return "unsupported";
    if (code == "below_score") return "selection";
    if (code == "robots_wait" || code == "hourly_cap" || code.ends_with("_deferred")) return "deferred";
    if (code.ends_with("_limit") || code == "seeds_skipped" || code == "bound_exceeded" || code == "budget_exhausted")
        return "budget";
    if (code == "cancelled" || code == "interrupted") return "interrupted";
    if (code.starts_with("terms_") || code.starts_with("robots_") || code.ends_with("_excluded") ||
        code.ends_with("_refused") || code.ends_with("out_of_scope") || code == "port_not_allowed" ||
        code == "blocked" || code == "challenge_not_solved")
        return "policy";
    return "failed";
}
}  // namespace

Value* Coverage::entry(const std::string& key) {
    if (auto found = rows_.find(key); found != rows_.end()) return &found->second;
    if (rows_.size() == max_rows) {
        truncated_ = true;
        return nullptr;
    }
    return &rows_.emplace(key, fields({{"candidate_sha256", key}})).first->second;
}

void Coverage::append(Value& row, const char* key, const Value& value) {
    if (!row.has(key)) row.set(key, Value::array());
    auto& values = row.find(key)->as_array();
    if (std::ranges::find(values, value) != values.end()) return;
    if (values.size() < (std::string_view(key) == "parents" ? 24U : max_related))
        values.push_back(value);
    else
        truncated_ = true;
}

void Coverage::lead(const std::string& url, const std::string& parent, const std::string& digest) {
    if (url.empty()) return;
    const auto key = key_of(url);
    std::lock_guard lock(mutex_);
    if (auto* row = entry(key)) {
        row->set("discovered", true);
        append(*row, "parents", fields({{"candidate_sha256", key_of(parent)}, {"source_sha256", digest}}));
    }
}

void Coverage::mark(const std::string& url, const std::string& stage) {
    if (url.empty()) return;
    const auto key = key_of(url);
    std::lock_guard lock(mutex_);
    if (auto* row = entry(key)) row->set(stage, true);
}

void Coverage::refuse(const std::string& url, const std::string& code) {
    const auto key = key_of(url);
    std::lock_guard lock(mutex_);
    if (auto* row = entry(key)) {
        const bool lookup = code == "robots_hourly_cap";
        const auto reason = lookup ? "hourly_cap" : code_of(code);
        auto refusal = fields({{"category", category(reason)}, {"code", reason}});
        if (reason == "hourly_cap") {
            refusal.set("retry", "when_host_capacity_returns");
            if (lookup) refusal.set("stage", "robots_lookup");
        }
        append(*row, "reasons", refusal);
    }
}

void Coverage::extracted(const std::string& url, const std::string& digest, const std::string& identity,
                         long long version, bool verified) {
    const auto key = key_of(url);
    std::lock_guard lock(mutex_);
    if (auto* row = entry(key)) {
        row->set("extracted", true);
        append(*row, "records",
               fields({{"identity_sha256", sha256_hex(identity)},
                       {"version", version},
                       {"source_sha256", digest},
                       {"verified", verified}}));
    }
}

void Coverage::schedule(const std::string& url, double due, double now) {
    std::lock_guard lock(mutex_);
    if (auto* row = entry(key_of(url))) {
        row->set("adaptive_due", due <= now);
        row->set("revisit_in_seconds", std::max(0.0, due - now));
    }
}

void Coverage::frontier(const std::string& site, size_t pending, double oldest, double now, long long checkpoint) {
    std::lock_guard lock(mutex_);
    const auto id = sha256_hex(site);
    if (frontiers_.size() == max_rows && !frontiers_.has(id)) {
        truncated_ = true;
        return;
    }
    frontiers_.set(id, fields({{"pending", static_cast<long long>(pending)},
                               {"oldest_seconds", pending ? std::max(0.0, now - oldest) : 0.0},
                               {"checkpoint", checkpoint}}));
}

void Coverage::merge(const Value& report) {
    std::lock_guard lock(mutex_);
    truncated_ |= flag(report, "truncated");
    if (const auto* prior = report.find("frontiers"))
        for (const auto& [id, detail] : prior->members()) {
            if (frontiers_.size() < max_rows || frontiers_.has(id))
                frontiers_.set(id, detail);
            else
                truncated_ = true;
        }
    for (const auto& source : report.find("candidates")->as_array())
        if (auto* row = entry(source.str("candidate_sha256"))) {
            for (const auto& [key, field] : source.members()) {
                if (field.is_array()) {
                    for (const auto& value : field.as_array())
                        append(*row, key.c_str(), value);
                } else if (key == "adaptive_due" || key == "revisit_in_seconds")
                    row->set(key, field);
                else if (field.is_bool() && field.as_bool())
                    row->set(key, true);
            }
        }
}

Value Coverage::report(bool interrupted) const {
    std::lock_guard lock(mutex_);
    auto candidates = Value::array(), counts = Value::object(), outcomes = Value::object();
    std::map<std::string, long long> reached, exclusive;
    for (const auto& [_, source] : rows_) {
        auto row = source;
        const auto* parents = source.find("parents");
        if (parents && parents->size() > 1) row.set("multiple_origins", true);
        if (parents && row.has("extracted")) {
            std::set<std::string> routes;
            for (const auto& parent : parents->as_array()) {
                auto it = rows_.find(parent.str("candidate_sha256"));
                if (it == rows_.end()) continue;
                for (const auto& [name, value] : it->second.members())
                    if (name.starts_with("reader_") && value.is_bool() && value.as_bool())
                        routes.insert(name.substr(7));
            }
            for (const auto& name : routes)
                ++reached[name];
            if (routes.size() == 1) ++exclusive[*routes.begin()];
        }
        for (const auto& [name, field] : row.members())
            if (field.is_bool() && field.as_bool()) counts.set(name, counts.integer(name) + 1);
        std::string outcome = "unresolved";
        if (row.has("extracted"))
            outcome = "extracted";
        else if (row.has("unchanged"))
            outcome = "unchanged";
        else if (row.has("known"))
            outcome = "known";
        else if (row.has("duplicate"))
            outcome = "duplicate";
        else if (row.has("reasons"))
            outcome = row.find("reasons")->as_array().back().str("category");
        else if (row.has("parsed"))
            outcome = "parsed";
        else if (interrupted)
            outcome = "interrupted";
        else if (row.has("published_feed") || row.has("published_sitemap"))
            outcome = "proposal";
        outcomes.set(outcome, outcomes.integer(outcome) + 1);
        row.set("outcome", outcome);
        candidates.push(std::move(row));
    }
    auto routes = Value::object();
    for (const auto& [name, count] : reached)
        routes.set(name, fields({{"reached", count}, {"only_observed_route", exclusive[name]}}));
    return fields({{"schema", "ghimera.coverage/1"},
                   {"routes", routes},
                   {"eligible_total", {}},
                   {"frontiers", frontiers_},
                   {"truncated", truncated_},
                   {"interrupted", interrupted},
                   {"stages", counts},
                   {"outcomes", outcomes},
                   {"candidates", candidates}});
}

void merge_coverage(Value& current, const Value& earlier) {
    if (!earlier.has("coverage")) return;
    Coverage log;
    log.merge(*earlier.find("coverage"));
    const auto* later = current.find("coverage");
    if (later) log.merge(*later);
    current.set("coverage", log.report(!later || flag(*later, "interrupted")));
}

std::string record_proof(const std::string& identity_digest, long long version, const std::string& source_digest) {
    return sha256_hex(json::dump(json::Array{identity_digest, version, source_digest}));
}

Value collection_coverage(const Value& run) {
    const auto* receipt = run.find("receipt");
    auto out = receipt && receipt->has("coverage") ? *receipt->find("coverage") : Coverage{}.report();
    out.set("state", code_of(run.str("state")));
    out.set("checkpoint", flag(run, "checkpoint"));
    out.set("observed", receipt && receipt->has("coverage"));
    if (!receipt) return out;
    out.set("spec_sha256", receipt->str("spec_sha256"));
    auto activity = Value::object();
    if (const auto* sites = receipt->find("sites"); sites && sites->is_object())
        for (const auto& [id, counts] : sites->members()) {
            auto metrics = Value::object();
            for (const char* name :
                 {"dynamic_actions", "dynamic_versions", "browser_rendered", "api_pages", "api_continuations",
                  "api_pending_rows", "api_walk_stopped", "api_terminal_page", "api_missing_fields"})
                if (counts.has(name)) metrics.set(name, counts.integer(name));
            if (metrics.size()) activity.set(id, std::move(metrics));
        }
    if (activity.size()) out.set("acquisition", std::move(activity));
    if (const auto* feed = receipt->find("feed")) {
        std::map<std::string, std::string> delivered;
        auto verified = Value::array();
        if (const auto* batches = feed->find("batches"))
            for (const auto& batch : batches->as_array()) {
                if (const auto* proofs = batch.find("verified_records"))
                    for (const auto& proof : proofs->as_array()) {
                        if (delivered.size() == max_rows)
                            out.set("truncated", true);
                        else
                            delivered.emplace(proof.as_array().at(0).as_string(), proof.as_array().at(1).as_string());
                    }
                if (const auto* objects = batch.find("keys"))
                    for (const auto& object : objects->as_array()) {
                        if (verified.size() == max_rows)
                            out.set("truncated", true);
                        else
                            verified.push(object.str("sha256"));
                    }
            }
        for (auto& row : out.find("candidates")->as_array())
            if (auto* records = row.find("records"))
                for (auto& record : records->as_array()) {
                    const auto proof = record_proof(record.str("identity_sha256"), record.integer("version"),
                                                    record.str("source_sha256"));
                    if (const auto it = delivered.find(proof); it != delivered.end()) {
                        record.set("verified", true);
                        record.set("batch_sha256", it->second);
                    }
                }
        out.set("delivery", fields({{"written", feed->integer("written")},
                                    {"pending", flag(*feed, "delivery_pending")},
                                    {"verified_batches", verified}}));
    }
    return out;
}

Value research_coverage(const Value& result, bool queued) {
    const auto* harvest = result.find("harvest");
    if (!harvest || !harvest->has("documents") || !harvest->has("ledger"))
        throw std::invalid_argument("missing research evidence");
    const auto* receipt = harvest->find("receipt");
    const auto* settings = receipt ? receipt->find("effective_config") : nullptr;
    if (!settings || !settings->is_object()) throw std::invalid_argument("missing research settings");
    const auto& config = *settings;
    const auto* minimum = config.find("min_link_score");
    Coverage log;
    std::string stop;
    bool limited = false;
    for (const auto& step : harvest->find("ledger")->as_array()) {
        const auto event = step.str("event"), url = step.str("url");
        if (event == "stop") stop = code_of(step.str("reason"));
        if (url.empty()) continue;
        if (event == "policy" && step.str("reason") == "omissions_truncated") limited = true;
        if (event == "policy" && (step.str("reason") == "scoring_limit" || step.str("reason") == "link_limit" ||
                                  step.str("reason") == "below_score"))
            log.refuse(url, step.str("reason"));
        if (event == "discovery") log.mark(url, "discovered");
        if (event == "scoring" && minimum && minimum->is_number()) {
            const auto* similarity = step.find("similarity");
            const auto* links = similarity ? similarity->find("links") : nullptr;
            if (links && links->is_array()) {
                for (const auto& link : links->as_array())
                    if (const auto* score = link.find("score"); score && score->as_number() < minimum->as_number())
                        log.refuse(link.str("url"), "below_score");
            }
        }
        if (event == "fetch") {
            log.mark(url, "admitted");
            if (step.integer("status") == 200) log.mark(url, "acquired");
        }
        if (event == "retained_source") log.mark(url, "retained");
        if (!step.str("refusal").empty()) {
            auto code = step.str("refusal");
            const auto detail = step.str("detail");
            for (const auto* original :
                 {"robots_wait", "robots_hourly_cap", "hourly_cap", "robots_disallowed", "terms_refused",
                  "terms_undecided", "redirect_out_of_scope", "blocked", "binary_document", "port_not_allowed"})
                if (detail == original || detail.starts_with(std::string(original) + ": ")) code = original;
            log.refuse(url, code);
        }
    }
    std::set<std::string> dynamic_urls;
    if (const auto* extraction = config.find("extraction"))
        if (const auto* profiles = extraction->find("profiles"); profiles && profiles->is_array())
            for (const auto& profile : profiles->as_array()) {
                const auto* reader = profile.find("native_reader");
                const auto* site = reader ? reader->find("site") : nullptr;
                if (!site || !site->has("seeds")) continue;
                for (const auto& seed : site->find("seeds")->as_array()) {
                    log.mark(seed.str("url"), "reader_" + code_of(seed.str("kind")));
                    if (site->has("dynamic") && seed.str("kind") == "list") dynamic_urls.insert(seed.str("url"));
                }
            }
    size_t discovery_bytes = 8 * 1024 * 1024;
    for (const auto& doc : harvest->find("documents")->as_array()) {
        const auto url = doc.str("url"), digest = doc.str("sha256");
        const auto bytes = record::unpack(doc.str("raw"));
        if (sha256_hex(bytes) != digest) throw std::invalid_argument("source digest mismatch");
        log.extracted(url, digest, url, 1, true);
        if (!doc.has("extracted") || !doc.find("extracted")->has("links") || !doc.has("duplicate_urls"))
            throw std::invalid_argument("missing document relationships");
        const auto& extracted = *doc.find("extracted");
        if (const auto* parse = extracted.find("extraction");
            parse && parse->str("parser_revision") == "ghimera-native/records" && parse->integer("omitted_links") > 0)
            log.refuse(url, "record_link_limit");
        if (const auto* feed = extracted.find("source_feed"); feed && feed->is_object())
            log.mark(url, feed->str("format") == "sitemap" ? "reader_sitemap" : "reader_feed");
        else if (const auto* html = extracted.find("extraction"); html && html->is_object() && archive_path(url))
            log.mark(url, "reader_list");
        if (const auto canonical = extracted.str("canonical_url"); !canonical.empty() && canonical != url)
            log.mark(url, "canonical_claim");
        if (const auto* parse = extracted.find("extraction");
            parse && parse->is_object() && !extracted.has("native_rows") && !parse->str("encoding").empty() &&
            !record::given(doc, "rendered") && !record::given(doc, "human_browser")) {
            if (bytes.size() > discovery_bytes)
                limited = true;
            else {
                discovery_bytes -= bytes.size();
                const HtmlDoc html(decode_body(bytes, "text/html; charset=" + parse->str("encoding")));
                const auto sources = published_sources(html, url, RobotsRules::allow_all());
                for (const auto& address : sources.feeds) {
                    log.lead(address, url, digest);
                    log.mark(address, "published_feed");
                }
                for (const auto& address : sources.sitemaps) {
                    log.lead(address, url, digest);
                    log.mark(address, "published_sitemap");
                }
            }
        }
        auto parent = digest;
        if (record::given(doc, "rendered")) {
            const auto& rendered = *doc.find("rendered");
            const auto html = record::unpack(rendered.str("html"));
            parent = sha256_hex(html);
            if (parent != rendered.str("html_sha256") || rendered.str("source_sha256") != digest)
                throw std::invalid_argument("rendered observation digest mismatch");
            log.mark(url, "route_chromium");
            if (dynamic_urls.contains(url)) {
                const auto trace = dynamic_evidence(html, digest);
                log.mark(url, "dynamic_" + code_of(trace.str("stop")));
                if (trace.has("resumed")) log.mark(url, "dynamic_resumed");
            }
        }
        for (const auto& link : extracted.find("links")->as_array())
            log.lead(link.str("url"), url, parent);
        for (const auto& duplicate : doc.find("duplicate_urls")->as_array())
            log.mark(duplicate.as_string(), "duplicate");
    }
    auto report = log.report();
    if (limited) report.set("truncated", true);
    report.set("stop", code_of(result.str("stop_reason", stop)));
    report.set("collection_stop", code_of(receipt->str("stop_reason")));
    report.set("requests", receipt->integer("fetches"));
    report.set("bytes", receipt->integer("bytes_read"));
    if (auto evidence = harvest->find("delegation")) report.set("delegation", delegation::summary(*evidence));
    report.set("delivery", queued ? "queued" : "unknown");
    return report;
}

}  // namespace ghn
