#include "publisher_state.hpp"

#include <algorithm>
#include <climits>
#include <map>
#include <set>

#include "item.hpp"
#include "publisher.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

constexpr char kImport[] = "publisher_import";

struct Route {
    const Spec* spec;
    const Site* site;
};

struct Version {
    int number;
    std::string digest, etag, last_modified;
};

struct Snapshot {
    std::string source, fingerprint, day;
    int written;
    json::Value writer, cursor;
    std::map<std::string, Route> sites;
    std::map<std::string, Route> hosts;
    std::map<std::string, Version> seen;
    std::map<std::string, std::vector<State::PublisherLead>> articles;
    std::map<std::string, std::vector<std::string>> sitemaps;
    std::map<std::string, json::Array> documents;
    std::map<std::string, double> deferred;
};

void require(bool allowed, const char* detail) {
    if (!allowed) throw std::invalid_argument(detail);
}

const json::Value& object(const json::Value& record, const std::string& key) {
    static const auto empty = json::Value::object();
    auto* value = record.find(key);
    if (!value) return empty;
    require(value->is_object(), "publisher snapshot has an invalid object");
    return *value;
}

std::string validator(const json::Value& record, const std::string& key) {
    const auto* field = record.find(key);
    if (!field || field->is_null()) return {};
    require(field->is_string(), "publisher validator is not text");
    auto value = field->as_string();
    const auto control_byte = [](unsigned char c) { return (c < ' ' && c != '\t') || c == 127; };
    require(value.size() <= 8192 && std::none_of(value.begin(), value.end(), control_byte), "publisher validator is invalid");
    return value;
}

Version read_version(const json::Value& record) {
    static const Regex hash("\\A[0-9a-f]{64}\\z");
    const auto version = record.integer("version");
    auto digest = record.str("digest");
    require(version > 0 && version < INT_MAX && hash.search(digest).has_value(), "publisher version or digest is invalid");
    return {static_cast<int>(version), std::move(digest), validator(record, "etag"), validator(record, "last_modified")};
}

json::Value write_version(const Version& version) {
    auto value = json::Value::object();
    value.set("version", version.number);
    value.set("digest", version.digest);
    value.set("etag", version.etag);
    value.set("last_modified", version.last_modified);
    return value;
}

bool is_publisher_source(const std::string& name) { return name == "official_media" || name == "web_news"; }

Snapshot load_snapshot(const std::vector<Spec>& recipes, const std::string& bytes) {
    require(!recipes.empty(), "supply the entire set of standing publisher recipes");
    Snapshot data;
    data.source = recipes.front().record_source;
    data.writer = json::parse(bytes);
    require(data.writer.str("schema") == format_name("external-collector-state/1"), "unsupported publisher state schema");
    data.day = data.writer.str("day");
    auto day = publisher_date(data.day);
    auto written = data.writer.integer("written_today", -1);
    require(day && day->precision == "day" && written >= 0 && written <= INT_MAX, "publisher daily usage is invalid");
    data.written = static_cast<int>(written);
    auto* cursor = data.writer.find("cursor");
    require(cursor && (cursor->is_object() || (cursor->is_null() && !written)), "publisher snapshot has no committed cursor");
    data.cursor = cursor->is_object() ? std::move(*cursor) : json::Value::object();
    require(data.cursor.str("frontier_schema", format_name("web-frontier/1")) == format_name("web-frontier/1"),
            "unsupported publisher frontier schema");
    std::map<std::string, std::string> digests;
    std::map<std::string, std::string> bare_hosts;
    for (const auto& spec : recipes) {
        require(is_publisher_source(data.source) && spec.source_id() == SourceId{data.source} && spec.publisher_articles &&
                digests.emplace(spec.watch_id, spec.digest).second, "publisher recipes must share one source and have unique watch IDs");
        for (const auto& site : spec.sites) {
            const Route route{&spec, &site};
            require(data.sites.emplace(site.site_id, route).second, "publisher site IDs repeat across recipes");
            for (const auto& host : site.hosts) {
                auto bare = starts_with(host, "www.") ? host.substr(4) : host;
                auto [entry, inserted] = bare_hosts.emplace(bare, site.site_id);
                require(host.find('*') == std::string::npos && (inserted || entry->second == site.site_id) &&
                        data.hosts.emplace(host, route).second, "publisher recipes have ambiguous or non-exact hosts");
            }
        }
    }
    auto identity = json::Value::array();
    identity.push(sha256_hex(bytes));
    for (const auto& [watch, digest] : digests) identity.push(digest);
    data.fingerprint = sha256_hex(canonical_bytes(identity));

    for (const auto& [url, version] : object(data.cursor, "seen").members()) {
        require(!url.empty() && py_len(url) <= 1024 && publisher_url(url) == url && data.hosts.count(url_host(url)),
                "committed publisher URL does not map to a recipe site");
        require(data.seen.emplace(url, read_version(version)).second, "publisher snapshot has duplicate article IDs");
    }
    for (const auto& [site, entries] : object(data.cursor, "frontiers").members()) {
        const auto route = data.sites.find(site);
        require(route != data.sites.end() && entries.is_array() && entries.size() <= State::publisher_frontier_limit,
                "publisher frontier has an unknown site or exceeds capacity");
        const auto& scope = *route->second.site;
        std::set<std::pair<std::string, std::string>> unique;
        for (const auto& lead : entries.as_array()) {
            require(lead.is_array() && lead.size() >= 2 && lead.size() <= 3, "invalid publisher frontier entry");
            const auto& fields = lead.as_array();
            const auto& url = fields[0].as_string();
            const auto& kind = fields[1].as_string();
            const auto date = fields.size() == 3 ? fields[2].as_string() : std::string();
            require(!url.empty() && publisher_url(url) == url && data.hosts.count(url_host(url)) &&
                    data.hosts.at(url_host(url)).site == &scope && unique.emplace(url, kind).second,
                    "publisher frontier repeats an entry or leaves its site");
            if (kind == "article") {
                require(py_len(url) <= 1024 && (date.empty() || publisher_date(date).has_value()), "invalid pending publisher article");
                require(std::none_of(scope.stop.begin(), scope.stop.end(), [&](const std::string& pattern) {
                            return Regex(pattern).search(url).has_value();
                        }), "pending publisher article matches a recipe exclusion");
                // A saved article is already a discovered lead. Its declared site and the live
                // terms/robots gates still apply when native collection takes it from the queue.
                data.articles[site].emplace_back(url, "", date);
            } else if (kind == "sitemap") {
                require(date.empty() && std::any_of(scope.seeds.begin(), scope.seeds.end(), [](const Seed& seed) {
                            return seed.kind == "sitemap";
                        }), "pending sitemap requires a declared sitemap seed on its site");
                require(std::none_of(scope.stop.begin(), scope.stop.end(), [&](const std::string& pattern) {
                            return Regex(pattern).search(url).has_value();
                        }), "pending sitemap matches a recipe exclusion");
                data.sitemaps[site].push_back(url);
            } else {
                require(date.empty() && (kind == "feed" || kind == "list") &&
                        std::any_of(scope.seeds.begin(), scope.seeds.end(), [&](const Seed& seed) {
                            return seed.kind == kind && publisher_url(seed.url) == url;
                        }), "pending discovery document needs its matching feed or list seed");
                data.documents[site].push_back(lead);
            }
        }
    }
    for (const auto& [host, date] : object(data.cursor, "deferred_until").members()) {
        auto until = publisher_date(date.as_string());
        require(data.hosts.count(host) && until && until->precision != "day", "publisher cooldown has an unknown host or invalid time");
        require(data.deferred.emplace(host, until->epoch).second, "publisher snapshot repeats a cooldown host");
    }
    data.cursor.erase("seen");
    data.cursor.erase("frontiers");
    data.cursor.erase("deferred_until");
    return data;
}

}  // namespace

std::string publisher_delivery_counter(const std::string& watch) { return "publisher:" + watch; }

std::string publisher_comment_delivery_counter(const std::string& watch) { return "publisher-comments:" + watch; }

bool publisher_comment_method(const std::string& method) {
    return method == "publisher_comment_html" || method == "publisher_comment_json";
}

bool has_publisher_import(State& state, const std::string& source) {
    return state.control_get(kImport, source).has_value();
}

json::Value publisher_delivery_checkpoint(const json::Value& item) {
    const auto* watch = item.find("watch");
    if (!watch) return {};
    const auto method = watch->str("extraction");
    const auto* origin = item.find("provider_record");
    const auto id = item.str("item_id");
    const bool publisher_document = method == "document_worker" && origin && origin->has("document_parse") &&
        !id.empty() && origin->str("discovery_url") == id;
    if (method != "publisher_html" && method != "publisher_rendered_html" && method != "publisher_pdf" && !publisher_document)
        return {};
    const auto* http = origin ? origin->find("http") : nullptr;
    const auto* author = item.find("author");
    const auto digest = publisher_legacy_digest(item.str("url"), item.str("title"), item.str("text"), item.str("language"),
                                               item.str("published_at"), author ? author->str("name") : "");
    auto row = write_version({static_cast<int>(item.integer("version")), digest,
                              http && method != "publisher_rendered_html" ? http->str("etag") : "",
                              http && method != "publisher_rendered_html" ? http->str("last_modified") : ""});
    row.set("watch", watch->str("watch_id"));
    row.set("key", watch->str("site_id") + ":" + id);
    row.set("id", id);
    return row;
}

json::Value import_publisher_state(const std::vector<Spec>& recipes, const std::string& bytes, State* state, double now) {
    auto data = load_snapshot(recipes, bytes);
    const auto today = utc_day(now);
    const int spent = data.day == today ? data.written : 0;
    bool already = false;
    if (state) state->transaction([&] {
        if (auto previous = state->control_get(kImport, data.source)) {
            require(*previous == data.fingerprint, "a different publisher snapshot or recipe set is already imported");
            already = true;
            return;
        }
        for (const auto& spec : recipes)
            require(!state->has_items(spec.watch_id) && !state->has_pending_watch(data.source, spec.watch_id),
                    "use a clean publisher watch for handoff");
        for (const auto& [id, route] : data.sites)
            require(state->publisher_leads(route.spec->watch_id, id, 1).empty() &&
                    state->pending_publisher_sitemaps(route.spec->watch_id, id).empty(), "publisher watch already has a native frontier");
        for (const auto& [url, version] : data.seen) {
            const auto route = data.hosts.at(url_host(url));
            state->save_item(route.spec->watch_id, publisher_item_key(*route.site, url), url, url, version.etag,
                             version.last_modified, "publisher:" + version.digest, version.number, now, true, false);
        }
        for (const auto& [id, leads] : data.articles) {
            const auto route = data.sites.at(id);
            require(state->queue_publisher_leads(route.spec->watch_id, id, leads), "publisher frontier exceeds native capacity");
        }
        for (const auto& [id, maps] : data.sitemaps) {
            const auto route = data.sites.at(id);
            state->begin_publisher_sitemaps(route.spec->watch_id, id, maps);
        }
        for (const auto& [host, until] : data.deferred)
            if (until > now) state->cool(host, until);
        if (spent) {
            require(state->written_on(data.source, kCollector, today) <= INT_MAX - spent, "publisher daily usage overflows");
            state->add_written(data.source, kCollector, today, spent);
        }
        state->control_set(kImport, data.source, data.fingerprint);
    });
    auto result = json::Value::object();
    result.set("schema", "ghimera.publisher-state-import/1");
    result.set("source", data.source);
    result.set("watch_count", recipes.size());
    result.set("versions", data.seen.size());
    size_t queued = 0, documents = 0, maps_queued = 0;
    for (const auto& [site, leads] : data.articles) queued += leads.size();
    for (const auto& [site, leads] : data.documents) documents += leads.size();
    for (const auto& [site, maps] : data.sitemaps) maps_queued += maps.size();
    result.set("pending_articles", queued);
    result.set("pending_sitemaps", maps_queued);
    result.set("declared_discovery_documents", documents);
    result.set("written_today", spent);
    result.set("dry_run", !state);
    result.set("already_imported", already);
    return result;
}

json::Value export_publisher_state(const std::vector<Spec>& recipes, const std::string& bytes, State& state, double now) {
    auto data = load_snapshot(recipes, bytes);
    require(state.control_get(kImport, data.source) == data.fingerprint, "publisher rollback requires the original import inputs");
    const auto today = utc_day(now);
    long long spent = data.day == today ? data.written : 0;
    auto frontiers = json::Value::object();
    std::set<std::string> hosts;
    for (const auto& [host, route] : data.hosts) hosts.insert(host);
    for (const auto& spec : recipes) {
        require(!state.has_pending_watch(data.source, spec.watch_id), "settle the publisher outbox before rollback");
        const auto exact_hosts = "publisher_exact_hosts:" + spec.watch_id;
        std::string after;
        long long advanced = 0;
        for (;;) {
            auto versions = state.item_versions(spec.watch_id, after, 500);
            if (versions.empty()) break;
            for (const auto& [key, version] : versions) {
                after = key;
                const auto separator = key.find(':');
                require(separator != std::string::npos, "native publisher checkpoint has no site");
                const auto id = key.substr(0, separator);
                auto site = data.sites.find(id);
                auto url = key.substr(separator + 1);
                const auto host = url_host(url);
                const bool original_site = site != data.sites.end() && site->second.spec == &spec && site->second.site->allows(host);
                if (!original_site) {
                    require(state.control_get(exact_hosts, host) == id,
                            "native publisher checkpoint does not map to an original or refreshed recipe site");
                }
                require(publisher_url(url) == url, "native publisher checkpoint is not a publisher URL");
                auto original = data.seen.find(url);
                const int old = original == data.seen.end() ? 0 : original->second.number;
                if (old == version) continue;
                const auto saved = state.control_get(data.source + "_delivery:" + spec.watch_id, key);
                require(saved && version > old, "publisher version history needs reconciliation before rollback");
                auto row = json::parse(*saved);
                auto delivered = read_version(row);
                require(row.str("id") == url && delivered.number == version,
                        "publisher version history needs reconciliation before rollback");
                data.seen.insert_or_assign(url, std::move(delivered));
                advanced += version - old;
            }
        }
        const auto counter = publisher_delivery_counter(spec.watch_id);
        require(state.total_written(data.source, counter) == advanced, "publisher delivery ledger needs reconciliation before rollback");
        spent += state.written_on(data.source, counter, today);
        spent += state.written_on(data.source, publisher_comment_delivery_counter(spec.watch_id), today);

        Spec active = spec;
        json::Value aliases = json::Value::object();
        if (auto owner = state.control_get("standing_owner", spec.watch_id)) {
            const auto held = state.control_get("collections", *owner);
            require(held.has_value(), "publisher rollback cannot find the standing collection");
            const auto collection = json::parse(*held);
            const auto stored = state.control_get("revision:" + collection.str("configuration_id"), collection.str("revision"));
            require(stored.has_value(), "publisher rollback cannot find the standing revision");
            const auto revision = json::parse(*stored);
            if (const auto* presented = revision.find("manifest_site_ids")) {
                const auto* raw = revision.find("spec");
                require(raw != nullptr, "publisher rollback cannot find the standing recipe");
                active = spec_from_value(*raw);
                aliases = *presented;
                require(active.owner() == WatchOwner{SourceId{data.source}, spec.watch_id} && active.publisher_articles,
                        "publisher rollback standing recipe identity changed");
            }
        }
        for (const auto& site : active.sites) {
            hosts.insert(site.hosts.begin(), site.hosts.end());
            json::Array entries;
            for (auto& document : data.documents[site.site_id]) {
                const auto& fields = document.as_array();
                if (std::any_of(site.seeds.begin(), site.seeds.end(), [&](const Seed& seed) {
                    return seed.kind == fields[1].as_string() && publisher_url(seed.url) == fields[0].as_string();
                })) entries.push_back(std::move(document));
            }
            const auto queued = state.publisher_leads(spec.watch_id, site.site_id, State::publisher_frontier_limit);
            const auto maps = state.pending_publisher_sitemaps(spec.watch_id, site.site_id);
            require(entries.size() + queued.size() + maps.size() <= State::publisher_frontier_limit,
                    "incumbent publisher frontier would overflow");
            for (const auto& url : maps) entries.emplace_back(json::Array{url, "sitemap", ""});
            for (const auto& [url, title, date] : queued) entries.emplace_back(json::Array{url, "article", date});
            const auto projected_id = aliases.str(site.site_id, site.site_id);
            require(!frontiers.has(projected_id), "publisher rollback manifest site IDs repeat across watches");
            frontiers.set(projected_id, std::move(entries));
        }
    }

    auto seen = json::Value::object();
    for (const auto& [url, version] : data.seen) seen.members().emplace_back(url, write_version(version));
    auto deferred = json::Value::object();
    for (const auto& host : hosts) {
        const auto until = state.host(host).cooldown_until;
        if (until > now) deferred.set(host, utc_iso(until));
    }
    data.cursor.set("seen", std::move(seen));
    data.cursor.set("frontiers", std::move(frontiers));
    data.cursor.set("frontier_schema", format_name("web-frontier/1"));
    data.cursor.set("deferred_until", std::move(deferred));
    data.writer.set("cursor", std::move(data.cursor));
    data.writer.set("day", today);
    data.writer.set("written_today", spent);
    return data.writer;
}

}  // namespace ghn
