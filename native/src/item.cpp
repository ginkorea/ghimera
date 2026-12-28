#include "item.hpp"
#include "record_contract.hpp"
#include "compat/records.hpp"

#include <functional>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <string_view>

#include "rx.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {

std::string item_schema() { return format_name("external-item/2"); }
const char* const kCollector = "ghimera-native";
const char* const kVersion = "1.0.0-rc.1";

const std::vector<std::string> kItemFields = {
    "record_source", "item_id", "version", "url", "title", "text", "language", "published_at", "author", "thread",
    "engagement", "reach", "place", "community", "collected_via", "media", "provenance", "provider_record",
    "watch", "event", "grounding", "conversation", "context", "media_refs"};

const std::vector<std::string>& item_sources() {
    static const std::vector<std::string> all = [] {
        std::vector<std::string> list;
        for (const auto& entry : record_contracts()) list.emplace_back(entry.name);
        list.insert(list.end(), names().official_sources.begin(), names().official_sources.end());
        return list;
    }();
    return all;
}

namespace {
std::atomic<bool> any_source{false};
}

void deliver_any_source() { any_source = true; }

std::string undeliverable_source(const std::string& source) {
    if (std::find(item_sources().begin(), item_sources().end(), source) != item_sources().end()) return "";
    static const Regex name("\\A[a-z][a-z0-9_]{0,40}\\z");
    if (any_source && name.search(source)) return "";
    return "record_source '" + source + "' is not one that items are delivered under (" + join(item_sources(), ", ") +
           "); --any-source allows another name";
}

bool official_source(const std::string& source) {
    return std::find(names().official_sources.begin(), names().official_sources.end(), source) != names().official_sources.end();
}

bool person_ruling_given(const std::string& ruling) {
    if (names().person_rulings.empty()) return ruling.find_first_not_of(" \t") != std::string::npos;
    return std::any_of(names().person_rulings.begin(), names().person_rulings.end(), [&](const auto& one) { return ruling.find(one) != std::string::npos; });
}

const std::vector<std::string>& person_sources() {
    static const auto reviewed = [] {
        std::vector<std::string> list;
        for (const auto& entry : record_contracts())
            if (entry.authors == AuthorScope::reviewed_platform) list.emplace_back(entry.name);
        return list;
    }();
    return reviewed;
}

namespace {

const std::map<std::string, std::vector<std::string>>& blocks() {
    static const std::map<std::string, std::vector<std::string>> b = {
        {"author", {"id", "handle", "name", "scope", "kind", "followers", "following", "posts_count", "verified", "location_text"}},
        {"thread", {"post_id", "parent_id", "root_id", "quoted_id", "reposted_id", "post_kind"}},
        {"engagement", {"captured_at", "likes", "shares", "replies", "quotes", "views"}},
        {"reach", {"basis", "value", "captured_at"}},
        {"place", {"lat", "lon", "name", "country"}},
        {"community", {"id", "name", "kind", "url"}},
        {"media", {"kind", "id", "url", "duration_s", "bytes", "mime", "has_audio", "audio_key", "audio_sha256"}},
        {"provenance", {"collector", "version", "fetched_at", "user_agent", "rate", "robots", "terms_decision_id"}},
        {"watch", {"watch_id", "spec_sha256", "site_id", "item_kind", "run_id", "change", "final_url", "http_status",
                   "content_type", "content_sha256", "body_sha256", "extraction", "language_source", "published_raw",
                   "published_precision", "link_text", "links", "egress", "robots_reason", "content_signal",
                   "impersonation", "watch_item_id"}},
        {"event", {"start", "end", "organiser"}},
        {"grounding", {"from_site", "query", "citation_url", "provider"}},
        {"conversation", {"conversation_id", "platform", "board", "thread_key", "canonical_url", "title", "post_count",
                          "complete", "closed", "omitted", "posts", "participants", "growth", "answers"}},
        {"context", {"conversation_id", "conversation_version", "n", "replies_to", "answered", "opening"}},
    };
    return b;
}

[[noreturn]] void refuse(const std::string& field, const std::string& detail, const std::string& code = "invalid_item") {
    throw ItemRefused(code, field, detail);
}

const std::string& text(const json::Value& v, std::string_view field) {
    if (!v.is_string()) refuse(std::string(field), "must be a string");
    return v.as_string();
}

void optional_text(const json::Value* v, const std::string& field) {
    if (!v || v->is_null()) return;
    if (py_strip(text(*v, field)).empty()) refuse(field, "is null when absent, never an empty string");
}

void instant(const json::Value* v, const std::string& field) {
    if (!v) refuse(field, "is required", "missing_field");
    if (!parse_instant(text(*v, field))) refuse(field, "is an ISO-8601 time with its offset");
}

void count(const json::Value* v, const std::string& field) {
    if (!v || v->is_null()) return;
    if (!v->is_int() || v->as_int() < 0) refuse(field, "is a whole number, 0 or more, or null");
}

void one_of(const json::Value* v, const std::vector<std::string>& options, const std::string& field, bool optional = true) {
    if (!v || v->is_null()) {
        if (optional) return;
        refuse(field, "is required", "missing_field");
    }
    if (!v->is_string() || std::find(options.begin(), options.end(), v->as_string()) == options.end())
        refuse(field, "is one of " + join(options, ", "));
}

void only(const json::Value& obj, const std::vector<std::string>& allowed, const std::string& path) {
    for (const auto& [k, v] : obj.members())
        if (std::find(allowed.begin(), allowed.end(), k) == allowed.end())
            refuse(path.empty() ? k : path + "." + k, "is not a field of " + item_schema(), "unknown_field");
}

void check_url(const json::Value* v, const std::string& field) {
    if (!v) return;
    const std::string& s = text(*v, field);
    static const Regex http("\\Ahttps?://[^\\s/]+");
    if (!s.empty() && !http.search(s)) refuse(field, "is empty or an http(s) URL");
}

}  // namespace

static void validate_item(const json::Value& item, const std::string& schema, bool for_delivery) {
    if (!item.is_object()) refuse("item", "is a JSON object");
    if (item.str("schema") != schema) refuse("schema", "is " + schema, "wrong_schema");
    std::vector<std::string> allowed = kItemFields;
    allowed.insert(allowed.begin(), "schema");
    only(item, allowed, "");
    for (const char* name : {"record_source", "item_id", "version", "provenance", "provider_record"})
        if (!item.has(name)) refuse(name, "is required", "missing_field");
    const auto source = text(*item.find("record_source"), "record_source");
    if (for_delivery) {
        if (const auto why = undeliverable_source(source); !why.empty()) refuse("record_source", why);
    } else {
        static const Regex name(R"(\A[a-z][a-z0-9_]{0,40}\z)");
        if (!name.search(source)) refuse("record_source", "invalid published source name");
    }
    const std::string& id = text(*item.find("item_id"), "item_id");
    if (py_strip(id).empty() || id.size() > 1024 || id.find('\n') != std::string::npos)
        refuse("item_id", "is one non-empty line, at most 1024 characters");
    const json::Value* version = item.find("version");
    if (!version->is_int() || version->as_int() < 1) refuse("version", "counts content changes from 1");
    check_url(item.find("url"), "url");
    for (const char* f : {"title", "text"})
        if (const json::Value* v = item.find(f)) text(*v, f);
    if (const json::Value* lang = item.find("language")) {
        static const Regex bcp("\\A(?:[A-Za-z]{2,3}(?:-[A-Za-z0-9]{1,8})*)?\\z");
        if (!bcp.search(text(*lang, "language"))) refuse("language", "is empty or a BCP 47 tag");
    }
    if (const json::Value* pub = item.find("published_at")) {
        const std::string& p = text(*pub, "published_at");
        static const Regex day("\\A\\d{4}-\\d{2}-\\d{2}\\z");
        if (!p.empty() && !day.search(p) && !parse_instant(p)) refuse("published_at", "is empty, a day, or a time with its offset");
    }
    for (const auto& [name, fields] : blocks()) {
        const json::Value* b = item.find(name);
        if (!b || b->is_null()) continue;
        if (!b->is_object()) refuse(name, "is a JSON object or null");
        only(*b, fields, name);
    }
    const json::Value& prov = *item.find("provenance");
    if (!prov.is_object()) refuse("provenance", "is required: an item without its collection record is not collected", "missing_field");
    static const Regex name_re("\\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\\z");
    if (!prov.find("collector") || !name_re.search(text(*prov.find("collector"), "provenance.collector")))
        refuse("provenance.collector", "is 1-64 of [A-Za-z0-9_-]", "invalid_name");
    if (!prov.find("version") || text(*prov.find("version"), "provenance.version").empty())
        refuse("provenance.version", "is required", "missing_field");
    instant(prov.find("fetched_at"), "provenance.fetched_at");
    const json::Value* ua = prov.find("user_agent");
    if (!ua || text(*ua, "provenance.user_agent").empty()) refuse("provenance.user_agent", "is required", "missing_field");
    if (ua->as_string().find('@') != std::string::npos) refuse("provenance.user_agent", "carries no personal data");
    const json::Value* rate = prov.find("rate");
    if (!rate || !rate->is_number() || !(rate->as_number() > 0) || !std::isfinite(rate->as_number()))
        refuse("provenance.rate", "is the per-host requests per second, above 0");
    const json::Value* robots = prov.find("robots");
    static const Regex override_re("\\Arobots_override:[A-Za-z0-9][A-Za-z0-9._-]{0,127}:[a-z][a-z0-9_-]{0,63}\\z");
    if (!robots || !robots->is_string() ||
        !(robots->as_string() == "allowed" || robots->as_string() == "api_terms" || override_re.search(robots->as_string())))
        refuse("provenance.robots", "is allowed, api_terms or robots_override:<decision>:<decided_by>");
    const json::Value* terms = prov.find("terms_decision_id");
    if (!terms || text(*terms, "provenance.terms_decision_id").empty())
        refuse("provenance.terms_decision_id", "is required: no recorded decision, no item", "missing_field");
    if (!item.find("provider_record")->is_object()) refuse("provider_record", "is a JSON object", "missing_field");
    if (const json::Value* a = item.find("author")) {
        for (const char* f : {"id", "handle", "name", "scope", "location_text"}) optional_text(a->find(f), std::string("author.") + f);
        if (const json::Value* scope = a->find("scope"))
            if (scope->as_string().find(':') != std::string::npos) refuse("author.scope", "has no ':'");
        one_of(a->find("kind"), {"person", "org", "media", "government", "bot", "unknown"}, "author.kind");
        for (const char* f : {"followers", "following", "posts_count"}) count(a->find(f), std::string("author.") + f);
        const bool platform_source = record_contract(source).authors != AuthorScope::site;
        if (!platform_source && (a->has("id") || a->has("handle")) && !a->has("scope"))
            refuse("author.scope", "names the site the account lives on whenever an account id or handle is given", "missing_field");
    }
    if (const json::Value* t = item.find("thread")) {
        for (const char* f : {"post_id", "parent_id", "root_id", "quoted_id", "reposted_id"}) optional_text(t->find(f), std::string("thread.") + f);
        one_of(t->find("post_kind"), {"post", "reply", "repost", "quote", "comment", "story", "video", "thread_start"}, "thread.post_kind");
    }
    if (const json::Value* e = item.find("engagement")) {
        instant(e->find("captured_at"), "engagement.captured_at");
        for (const char* f : {"likes", "shares", "replies", "quotes", "views"}) count(e->find(f), std::string("engagement.") + f);
    }
    if (const json::Value* c = item.find("community")) {
        optional_text(c->find("id"), "community.id");
        optional_text(c->find("name"), "community.name");
        if (!c->has("id") && !c->has("name")) refuse("community", "names its id, its name or both");
        one_of(c->find("kind"), {"group", "channel", compat::records::community_group, "board", "page", "outlet"}, "community.kind");
        check_url(c->find("url"), "community.url");
    }
    one_of(item.find("collected_via"), {"watchlist", "keyword", "replies", "comments"}, "collected_via");
    if (const json::Value* conv = item.find("conversation")) {
        if (!conv->has("conversation_id") || !conv->has("posts")) refuse("conversation", "names its id and its posts", "missing_field");
        if (!conv->find("posts")->is_array()) refuse("conversation.posts", "is a list of posts");
    }
    if (const json::Value* ctx = item.find("context")) {
        if (!ctx->has("conversation_id") || !ctx->has("conversation_version"))
            refuse("context", "names the conversation and the version it was read in", "missing_field");
    }
    if (const json::Value* refs = item.find("media_refs")) {
        if (!refs->is_array()) refuse("media_refs", "is a list of media positions");
        static const Regex outcome("\\A(?:stored|stored_dedup|" + outside_word("withheld_person") + "|withheld_unreadable|expired_before_capture"
                                   "|too_large|over_duration_cap|not_media|fetch_failed|store_failed|url_refused"
                                   "|host_refusing|http_[0-9]{3})\\z");
        for (const auto& r : refs->as_array()) {
            if (!r.is_object()) refuse("media_refs", "holds objects");
            only(r, {"ordinal", "kind", "kind_index", "url", "outcome", "sha256", "content_type", "bytes", "key"}, "media_refs");
            one_of(r.find("kind"), {"image", "video", "gif", "audio"}, "media_refs.kind", false);
            std::string o = r.str("outcome");
            if (!outcome.search(o)) refuse("media_refs.outcome", "is the media.record_media outcome vocabulary");
            bool stored = o == "stored" || o == "stored_dedup";
            static const Regex hex64("\\A[0-9a-f]{64}\\z");
            if (stored != r.has("sha256") || (stored && !hex64.search(r.str("sha256"))))
                refuse("media_refs.sha256", "is present, 64 hex, exactly when the outcome is stored");
            if (starts_with(o, "withheld_") && r.has("url")) refuse("media_refs.url", "is never kept for a withheld position");
        }
    }
    if (const auto* watch = item.find("watch"); watch && watch->str("change") == "withdrawn") {
        const auto method = record_contract(source).withdrawals;
        const bool stream = method == Withdrawal::stream && watch->str("extraction") == "jetstream";
        const bool message = method == Withdrawal::mapped_api && watch->str("extraction") == "api";
        if (!(stream || message) || prov.str("collector") != "ghimera-native" || watch->str("watch_id").empty() ||
            item.str("url").empty() || item.str("published_at").empty())
            refuse("watch.change", "withdrawal requires a native message or stream deletion and a stable locator");
        if (item.str("title") != "Withdrawn record" || !item.str("text").empty() ||
            !watch->str("link_text").empty() || (watch->find("links") && watch->find("links")->size()))
            refuse("watch.change", "withdrawal contains only lifecycle and collection metadata");
        for (const char* field : {"author", "thread", "engagement", "reach", "place", "media",
                                  "media_refs", "conversation", "context", "event", "grounding"})
            if (item.has(field)) refuse(field, "is omitted from a withdrawal");
        const auto& provider = *item.find("provider_record");
        if (stream) {
            only(provider, {"http", "raw", "time_us", "operation"}, "provider_record");
            if (provider.str("operation") != "delete" || provider.integer("time_us") <= 0 ||
                !item.str("item_id").starts_with("at://did:") || !provider.has("raw"))
                refuse("provider_record", "stream withdrawal requires a commit time, original and stable post");
        } else only(provider, {"http", "raw"}, "provider_record");
        if (const auto* raw = provider.find("raw")) {
            if (!raw->is_object()) refuse("provider_record.raw", "contains response digest metadata");
            if (stream) only(*raw, {"sha256", "bytes", "key"}, "provider_record.raw");
            else only(*raw, {"sha256", "bytes"}, "provider_record.raw");
        }
    }
    std::string t = item.str("text"), ti = item.str("title"), u = item.str("url");
    if (py_strip(t).empty() && py_strip(ti).empty() && u.empty())
        refuse("text", "an item says something: text, a title or a URL", "empty_item");
}

void check_item(const json::Value& item) { validate_item(item, item_schema(), true); }

void check_published_item(const json::Value& item, const std::string& format) {
    validate_item(item, format, false);
}

json::Value wire_order(const json::Value& item) {
    std::function<json::Value(const json::Value&)> drop_null = [&](const json::Value& v) -> json::Value {
        if (v.is_object()) {
            json::Value out = json::Value::object();
            for (const auto& [k, x] : v.members())
                if (!x.is_null()) out.members().emplace_back(k, drop_null(x));
            return out;
        }
        if (v.is_array()) {
            json::Value out = json::Value::array();
            for (const auto& x : v.as_array()) out.push(drop_null(x));
            return out;
        }
        return v;
    };
    json::Value out = json::Value::object();
    out.set("schema", item_schema());
    for (const auto& name : kItemFields) {
        const json::Value* v = item.find(name);
        if (!v || v->is_null()) continue;
        if (name == "provider_record") out.set(name, *v);  // verbatim
        else out.set(name, drop_null(*v));
    }
    return out;
}

std::string item_line(const json::Value& item) { return json::dump(wire_order(item)); }

}  // namespace ghn
