#include "delegated_evidence.hpp"

#include <map>
#include <set>

#include "coverage.hpp"
#include "artifact_policy.hpp"
#include "dates.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "runner.hpp"
#include "state.hpp"

namespace ghn::delegation {
namespace {
using ai::content_digest_of;
using ai::fields;
void require(bool ok) {
    if (!ok) throw std::invalid_argument("delegated evidence mismatch");
}
const Value& part(const Value& value, const char* key) {
    auto* held = value.find(key);
    require(held);
    return *held;
}
long long source_time(const Value& item, const Value& request) {
    if (request.str("clock") == "event") return part(item, "provider_record").integer("time_us") / 1000000;
    if (request.str("clock") == "captured") {
        auto date = parse_date(part(part(item, "provider_record"), "artifact").str("captured_at"));
        return date ? static_cast<long long>(date->epoch) : 0;
    }
    const auto parsed = parse_date(item.str("published_at"));
    return parsed ? static_cast<long long>(parsed->epoch) : 0;
}
std::string proof(const Value& item) {
    return record_proof(sha256_hex(item.str("item_id")), item.integer("version"),
                        part(item, "watch").str("body_sha256"));
}
std::string publisher_key(const Value& item) {
    if (auto provider = item.find("provider_record"); provider && provider->has("api_record_key"))
        return provider->str("api_record_key");
    if (auto thread = item.find("thread"); thread && thread->has("post_id")) return thread->str("post_id");
    return item.str("item_id");
}

Value relationships(const Value& rows) {
    auto links = Value::array();
    std::set<std::string> available;
    for (const auto& row : rows.as_array()) {
        const auto& item = part(row, "item");
        available.insert(publisher_key(item));
        available.insert(part(item, "watch").str("body_sha256"));
        if (auto provider = item.find("provider_record"); provider && provider->has("artifact"))
            available.insert(part(*provider, "artifact").str("record_id"));
    }
    for (const auto& row : rows.as_array()) {
        const auto& item = part(row, "item");
        if (auto provider = item.find("provider_record"); provider && provider->has("artifact")) {
            const auto& info = part(*provider, "artifact");
            for (auto edge : {"refers_to", "manifest_sha256", "descriptor_sha256", "playlist_sha256"}) {
                auto target = info.str(edge);
                if (target.empty()) continue;
                links.push(fields({{"from", row.str("record_sha256")},
                                   {"relation", edge},
                                   {"target_sha256", sha256_hex(target)},
                                   {"present", available.contains(target)}}));
            }
        }
        if (const auto* thread = item.find("thread")) {
            for (auto edge : {"parent_id", "root_id", "quoted_id", "reposted_id"}) {
                const auto target = thread->str(edge);
                if (target.empty() || target == publisher_key(item)) continue;
                links.push(fields({{"from", row.str("record_sha256")},
                                   {"relation", edge},
                                   {"target_sha256", sha256_hex(target)},
                                   {"present", available.contains(target)}}));
            }
        }
    }
    return links;
}

std::string identity(const Value& item) {
    return content_digest_of(json::Array{item.str("item_id"), item.integer("version")});
}
long long count(State& state, const std::string& kind, const std::string& id) {
    auto v = state.control_get(kind, id);
    return v ? std::stoll(*v) : 0;
}
void save(State& state, const std::string& id, const Value& counters) {
    state.control_set("delegation-usage", id, json::dump(counters));
}
void add(Value& counters, const std::string& key, long long n = 1) {
    counters.set(key, counters.integer(key) + n);
}

std::shared_ptr<const ai::KeptPage> page(const Value& row) {
    const auto& item = part(row, "item");
    auto p = std::make_shared<ai::KeptPage>();
    // Address the version, even when a publisher uses one endpoint for every row.
    p->url = item.str("url").substr(0, item.str("url").find_first_of("?#")) + "#ghimera-" + identity(item);
    p->title = item.str("title");
    if (p->title.empty()) p->title = item.str("item_id");
    p->text = item.str("text");
    if (p->text.empty()) p->text = p->title;
    p->language = item.str("language");
    if (p->language.empty()) p->language = "und";
    p->reading.decision = "accept";
    p->reading.kind = "source";
    p->reading.publisher = part(item, "watch").str("site_id");
    p->reading.language = p->language;
    p->reading.reason = "Verified bounded collection";
    p->raw = ai::sorted_json(fields({{"record_sha256", row.str("record_sha256")},
                                     {"source_sha256", part(item, "watch").str("body_sha256")},
                                     {"title", p->title},
                                     {"text", p->text}}));
    p->sha256 = sha256_hex(p->raw);
    return p;
}
}  // namespace

bool debit(State& state, const Value& request) {
    auto id = request.str("collection_id");
    auto n = count(state, "mission_requests", id);
    if (n >= request.integer("max_requests") || now_seconds() >= request.integer("deadline")) return false;
    state.control_set("mission_requests", id, std::to_string(n + 1));
    state.control_set("provider-inflight", "mission-" + id, std::to_string(n + 1));
    return true;
}

Value usage(State& state, const Value& request) {
    const auto id = request.str("collection_id");
    auto saved = state.control_get("delegation-usage", id);
    auto out = saved ? json::parse(*saved) : Value::object();
    auto attempts = count(state, "mission_requests", id);
    out.set("requests", attempts);
    out.set("units", attempts * request.integer("unit_cost"));
    for (auto field : {"requests", "units", "records", "bytes"})
        out.set(std::string("remaining_") + field, request.integer(std::string("max_") + field) - out.integer(field));
    return out;
}

// The caller holds the item-version and delivery outbox transaction.
bool stage(State& state, const Value& request, const Value& item, const RawBody& raw, long long now) {
    auto id = request.str("collection_id");
    auto counters = usage(state, request);
    const auto& watch = part(item, "watch");
    require(watch.str("watch_id") == "mission-" + id && watch.str("site_id") == request.str("site") &&
            watch.str("spec_sha256") == request.str("spec_sha256"));
    auto omit = [&](const char* reason) {
        add(counters, reason);
        save(state, id, counters);
        return false;
    };
    // The forum reader also emits a synthetic transcript of the posts.
    if (request.str("route") == "message_rows" && watch.str("item_kind") != "channel_message") return false;
    if (request.str("route") == "discussion" && watch.str("item_kind") != "forum_post") return false;
    auto published = source_time(item, request);
    if (!Request{request}.includes(published, now))
        return omit(!published && request.str("clock") != "observed" ? "unknown_time" : "outside_window");
    if (counters.integer("remaining_records") <= 0) return omit("record_limit");
    auto key = identity(item);
    if (state.control_get("delegation-items:" + id, key)) return false;
    auto digest = watch.str("body_sha256");
    auto row = fields({{"source_id", publisher_key(item)},
                       {"item", item},
                       {"observed", now},
                       {"request_sha256", content_digest_of(request)}});
    row.set("record_sha256", content_digest_of(row));
    const auto text = json::dump(row);
    const bool fresh = !state.control_get("delegation-digests:" + id, digest);
    // Reserve the encoded original once and room for two proof hashes and up to four relationships per row.
    const auto charge = static_cast<long long>(text.size() + 1280 + (fresh ? (raw.body.size() + 2) / 3 * 4 + 72 : 0));
    if (request.has("handoff_bytes") &&
        counters.integer("encoded_budget_used") + charge > request.integer("handoff_bytes"))
        return omit("handoff_limit");
    if (fresh) {
        require(sha256_hex(raw.body) == digest);
        const auto retained = static_cast<long long>(raw.body.size()) +
                              (request.has("artifact") ? part(request, "artifact").integer("size") : 0);
        if (retained > counters.integer("remaining_bytes")) return omit("byte_limit");
        state.control_set("delegation-originals:" + id, digest, record::pack(raw.body));
        state.control_set("delegation-digests:" + id, digest, std::to_string(raw.body.size()));
        add(counters, "bytes", retained);
    }
    add(counters, "encoded_budget_used", charge);
    state.control_set("delegation-items:" + id, key, text);
    add(counters, "records");
    if (counters.integer("records") == request.integer("max_records"))
        state.control_set("delegation-full", "mission-" + id, "1");
    save(state, id, counters);
    return true;
}

Value assemble(State& state, const Value& request, const Value& receipt) {
    auto id = request.str("collection_id");
    auto counters = usage(state, request);
    auto rows = Value::array(), originals = Value::object(), batches = Value::object();
    const auto& feed = part(receipt, "feed");
    require(!part(feed, "delivery_pending").as_bool());
    for (const auto& batch : part(feed, "batches").as_array())
        if (auto* proofs = batch.find("verified_records"))
            for (const auto& pair : proofs->as_array())
                batches.set(pair.as_array().at(0).as_string(), pair.as_array().at(1));
    for (const auto& [key, text] :
         state.control_list("delegation-items:" + id, "", request.integer("max_records") + 1)) {
        auto row = json::parse(text);
        const auto& item = part(row, "item");
        require(identity(item) == key);
        const auto digest = part(item, "watch").str("body_sha256");
        if (!originals.has(digest)) {
            auto saved = state.control_get("delegation-originals:" + id, digest);
            require(saved.has_value());
            originals.set(digest, *saved);
        }
        const auto batch = batches.str(proof(item));
        require(!batch.empty());
        row.set("batch_sha256", batch);
        row.set("citation_sha256", page(row)->sha256);
        rows.push(std::move(row));
    }
    const auto links = relationships(rows);
    auto gaps = Value::array();
    if (const auto* refused = receipt.find("refusals"))
        for (const auto& refusal : refused->as_array())
            gaps.push(refusal.str("reason"));
    for (const auto& relation : links.as_array())
        if ((relation.str("relation") == "parent_id" || request.has("artifact")) &&
            !part(relation, "present").as_bool())
            gaps.push("parent_unavailable");
    bool terminal = false;
    if (auto* sites = receipt.find("sites"); sites && sites->is_object())
        for (const auto& [_, site] : sites->members()) {
            terminal |= site.integer("api_terminal_page") > 0 || site.integer("artifact_complete") > 0;
            for (auto name : {"api_missing_fields", "api_pending_rows", "jetstream_profiles_gone",
                              "jetstream_unknown_withdrawal", "jetstream_malformed_events"})
                if (site.integer(name)) gaps.push(name);
            if (site.integer("api_throttled") && !terminal) gaps.push("api_throttled");
            for (auto name : {"api_throttled", "jetstream_events", "jetstream_late", "jetstream_overlap", "api_pages",
                              "thread_pages"})
                if (site.integer(name)) counters.set(name, site.integer(name));
        }
    for (auto name : {"record_limit", "byte_limit", "unknown_time", "handoff_limit"})
        if (counters.integer(name)) gaps.push(name);
    if (!terminal) gaps.push(request.str("route") == "api" ? "unconfirmed_end" : "provider_window");
    const bool limited = gaps.size() != 0;
    auto evidence = fields({{"schema", "ghimera.delegated-evidence/1"},
                            {"request", request},
                            {"request_sha256", content_digest_of(request)},
                            {"records", rows},
                            {"relationships", links},
                            {"omissions", gaps},
                            {"collection_run", receipt.str("run_id")},
                            {"originals", originals},
                            {"usage", counters},
                            {"receipt_sha256", content_digest_of(receipt)},
                            {"status", terminal && !limited ? "exhausted" : "partial"},
                            {"unknown_total", !terminal}});
    evidence.set("sha256", content_digest_of(evidence));
    return evidence;
}

Pages verify(const Value& evidence, const std::string& run, const Value& question, const char* directory) {
    const auto& p = part(evidence, "request");
    auto copy = evidence;
    copy.erase("sha256");
    require(evidence.str("schema") == "ghimera.delegated-evidence/1" &&
            content_digest_of(copy) == evidence.str("sha256"));
    require(content_digest_of(p) == evidence.str("request_sha256") && p.str("run_id") == run &&
            p.str("approval").size() == 64);
    for (auto field : {"admitted_at", "deadline", "from", "until", "expires_at"})
        require(p.integer(field) > 0 && p.integer(field) <= 253402300799LL);
    const auto& grant = part(p, "grant");
    require(content_digest_of(grant) == p.str("approval"));
    for (const auto& [key, value] : grant.members()) {
        if (key.starts_with("max_"))
            require(p.integer(key) >= 1 && p.integer(key) <= value.as_int());
        else if (key == "from")
            require(p.integer(key) >= value.as_int());
        else if (key == "until")
            require(p.integer(key) <= value.as_int());
        else
            require(p.has(key) && *p.find(key) == value);
    }
    if (grant.has("lookback_seconds"))
        require(grant.integer("lookback_seconds") > 0 && grant.integer("lookback_seconds") <= 31536000 &&
                p.integer("from") >= p.integer("admitted_at") - grant.integer("lookback_seconds") &&
                p.integer("until") <= p.integer("admitted_at"));
    require(p.integer("from") < p.integer("until") && p.integer("deadline") <= p.integer("expires_at") &&
            p.integer("deadline") > p.integer("admitted_at") &&
            p.integer("deadline") - p.integer("admitted_at") <= p.integer("max_seconds"));
    auto intent = fields({{"intent", question.str("intent")},
                          {"seeds", part(question, "seeds")},
                          {"languages", question.has("languages") ? part(question, "languages") : Value::array()}});
    require(content_digest_of(intent) == p.str("question_sha256"));
    require(evidence.str("collection_run") == p.str("collection_id") + "-0000000000000001");
    require(relationships(part(evidence, "records")) == part(evidence, "relationships"));
    require(evidence.str("status") == (part(evidence, "omissions").size() ? "partial" : "exhausted"));
    const auto& counters = part(evidence, "usage");
    require(p.integer("unit_cost") >= 1 && p.integer("unit_cost") <= 2147483647 && counters.integer("requests") >= 0 &&
            counters.integer("requests") <= 10000);
    const auto& originals = part(evidence, "originals");
    const auto& rows = part(evidence, "records").as_array();
    if (p.has("handoff_bytes"))
        require(counters.integer("encoded_budget_used") >= 0 &&
                counters.integer("encoded_budget_used") <= p.integer("handoff_bytes"));
    require(counters.integer("records") == static_cast<long long>(rows.size()) &&
            counters.integer("units") == counters.integer("requests") * p.integer("unit_cost"));
    for (auto field : {"requests", "units", "records", "bytes"})
        require(counters.integer(field) >= 0 && counters.integer(field) <= p.integer(std::string("max_") + field));
    long long bytes = 0;
    for (const auto& [digest, packed] : originals.members()) {
        auto raw = record::unpack(packed.as_string());
        require(sha256_hex(raw) == digest);
        bytes += raw.size();
    }
    if (auto a = p.find("artifact"); a && a->has("sha256") && !rows.empty()) {
        require(rows.size() == 1 && originals.size() == 1 && artifacts::verify_reference(*a, directory));
        bytes += a->integer("size");
    }
    require(bytes == counters.integer("bytes"));
    Pages pages;
    std::set<std::string> identities, used;
    for (auto row : rows) {
        const auto citation = row.str("citation_sha256"), record = row.str("record_sha256");
        require(row.str("batch_sha256").size() == 64);
        row.erase("batch_sha256");
        row.erase("citation_sha256");
        row.erase("record_sha256");
        require(content_digest_of(row) == record && row.str("request_sha256") == evidence.str("request_sha256"));
        const auto& item = part(row, "item");
        const auto& watch = part(item, "watch");
        require(row.str("source_id") == publisher_key(item) && watch.str("run_id") == evidence.str("collection_run"));
        require(!item.str("item_id").empty() && item.integer("version") > 0 &&
                identities.insert(identity(item)).second);
        require(watch.str("watch_id") == "mission-" + p.str("collection_id") && watch.str("site_id") == p.str("site") &&
                watch.str("spec_sha256") == p.str("spec_sha256"));
        require(originals.has(watch.str("body_sha256")) &&
                Request{p}.includes(source_time(item, p), row.integer("observed")));
        if (auto a = p.find("artifact")) {
            const auto& info = part(part(item, "provider_record"), "artifact");
            auto digest = watch.str("body_sha256");
            require(info.str("locator") == item.str("title") && info.str("format") == a->str("format") &&
                    info.str("source_sha256") == digest);
            if (a->has("target"))
                require(info.str("target") == a->str("target") && info.str("record_id") == item.str("title"));
            if (a->has("sha256")) {
                auto ref = json::parse(record::unpack(originals.str(digest)));
                require(ref.str("schema") == "ghimera.original/1" && ref.str("sha256") == a->str("sha256") &&
                        ref.integer("size") == a->integer("size") && info.str("sha256") == a->str("sha256") &&
                        info.integer("size") == a->integer("size"));
            }
        }
        used.insert(watch.str("body_sha256"));
        row.set("record_sha256", record);
        pages.push_back(page(row));
        require(pages.back()->sha256 == citation);
    }
    require(used.size() == originals.size());
    return pages;
}

Value summary(const Value& evidence) {
    auto out = fields({{"sha256", evidence.str("sha256")},
                       {"request_sha256", evidence.str("request_sha256")},
                       {"usage", part(evidence, "usage")},
                       {"status", evidence.str("status")},
                       {"unknown_total", part(evidence, "unknown_total")}});
    auto rows = Value::array();
    for (const auto& row : part(evidence, "records").as_array()) {
        const auto& item = part(row, "item");
        rows.push(fields({{"identity_sha256", sha256_hex(item.str("item_id"))},
                          {"version", item.integer("version")},
                          {"source_sha256", part(item, "watch").str("body_sha256")},
                          {"citation_sha256", row.str("citation_sha256")},
                          {"batch_sha256", row.str("batch_sha256")}}));
    }
    out.set("records", std::move(rows));
    out.set("relationships", part(evidence, "relationships"));
    out.set("omissions", part(evidence, "omissions"));
    out.set("collection_run", evidence.str("collection_run"));
    return out;
}
}  // namespace ghn::delegation
