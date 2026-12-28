#include "compat/streams.hpp"
#include "compat/records.hpp"
#include "atproto_stream.hpp"

#include <algorithm>
#include <charconv>
#include <set>

#include "url.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

constexpr auto post_collection = compat::streams::post_collection;
constexpr std::string_view post_path = compat::streams::post_path;

const json::Value& field(const json::Value& obj, const char* name) {
    static const json::Value absent;
    const auto* value = obj.find(name);
    return value ? *value : absent;
}

const json::Array& array(const json::Value& obj, const char* name) {
    const auto& value = field(obj, name);
    static const json::Array empty;
    return value.is_array() ? value.as_array() : empty;
}

void string_field(json::Value& target, const char* key, std::string value) {
    if (!value.empty()) target.set(key, std::move(value));
}

std::string reference(const json::Value& obj) {
    const auto uri = obj.str("uri");
    return uri.size() <= 2048 && starts_with(uri, "at://") && uri.find_first_of(" \r\t\n?#") == std::string::npos ? uri
                                                                                                                  : "";
}

bool record_key(const std::string& key) {
    static const Regex rkey("\\A[A-Za-z0-9_~.:-]{1,512}\\z");
    return key != "." && key != ".." && rkey.search(key).has_value();
}

std::string first_language(const json::Value& post) {
    const auto& langs = array(post, "langs");
    return !langs.empty() && langs.front().is_string() ? langs.front().as_string() : "";
}

std::string writer_digest(const std::string& id, const std::string& url, const json::Value& author,
                          const json::Value& thread, const json::Value& event) {
    const auto& post = field(field(event, "commit"), "record");
    auto payload = json::Value::object();
    payload.set("schema", format_name("external-item/1"));
    payload.set("record_source", compat::records::stream);
    payload.set("item_id", id);
    payload.set("url", url);
    payload.set("title", "");
    payload.set("text", post.str("text"));
    payload.set("language", first_language(post));
    payload.set("published_at", post.str("createdAt"));
    payload.set("author", author);
    payload.set("thread", thread);
    if (const auto* followers = author.find("followers")) {
        auto reach = json::Value::object();
        reach.set("basis", "followers");
        reach.set("value", *followers);
        payload.set("reach", std::move(reach));
    }
    payload.set("collected_via", "watchlist");
    payload.set("provider_record", event);
    return sha256_hex(canonical_bytes(payload));
}

}  // namespace

bool atproto_did(const std::string& actor) {
    static const Regex pattern("\\Adid:[a-z0-9]+:(?:[A-Za-z0-9_.:-]|%[0-9A-Fa-f]{2}){1,200}\\z");
    return pattern.search(actor).has_value();
}

bool atproto_actor(const std::string& actor) {
    static const Regex handle("\\A(?:[a-zA-Z0-9](?:[a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?\\.)+[a-zA-Z][a-zA-Z0-9-]{0,62}\\z");
    return atproto_did(actor) || (actor.size() <= 253 && handle.search(actor).has_value() && actor.back() != '-');
}

std::string atproto_post_url(const std::string& id, const std::string& canonical_origin) {
    const auto path = id.find(post_path);
    if (!starts_with(id, "at://") || path == std::string::npos || path <= 5)
        throw std::invalid_argument("invalid AT Protocol post URI");
    const auto did = id.substr(5, path - 5);
    const auto key = id.substr(path + post_path.size());
    if (!atproto_did(did) || !record_key(key)) throw std::invalid_argument("invalid AT Protocol post URI");
    return url_join(canonical_origin, "/profile/" + did + "/post/" + key);
}

std::string atproto_shard_counter(const std::string& watch) {
    return compat::streams::item_key + watch;
}

std::string atproto_state_watch(const Spec& spec, const Site& site) {
    return spec.stream_shards ? "jetstream:" + sha256_hex(spec.watch_id + "\n" + site.site_id) : spec.watch_id;
}

std::string atproto_scope(const std::string& watch, const std::string& site, const Seed& seed) {
    const auto& route = *seed.atproto_stream;
    auto scope = watch + "\n" + site + "\n" + seed.url + "\n" + route.profile_url + "\n" +
                 (route.allow_unfiltered ? "open\n" : "scoped\n");
    auto add = [&](std::vector<std::string> list) {
        std::sort(list.begin(), list.end());
        // The original three lists remain byte-identical for previously installed watches.
        json::Array values;
        for (auto& value : list)
            values.emplace_back(std::move(value));
        scope += json::dump(values) + "\n";
    };
    for (const auto* list : {&route.actors, &route.languages, &route.body_patterns})
        add(*list);
    if (!route.keywords.empty()) add(route.keywords);
    if (route.require_reported_place) scope += "reported-place\n";
    return sha256_hex(scope);
}

std::string atproto_subscription(const std::string& endpoint, const std::vector<std::string>& dids, int64_t cursor) {
    std::string target = endpoint + "?wantedCollections=" + post_collection;
    // Validated DIDs can contain URL escapes of their own. Preserve them through query decoding.
    for (const auto& did : dids) {
        target += "&wantedDids=";
        for (const char ch : did) {
            if (ch == '%')
                target += "%25";
            else
                target += ch;
        }
    }
    if (target.size() > 8000) throw std::invalid_argument("watchlist is too large for one subscription");
    return target + "&cursor=" + std::to_string(cursor);
}

std::optional<EventRecord> atproto_post(const json::Value& event, const AtprotoRecipe& recipe,
                                        std::span<const Regex> patterns) {
    // Jetstream post records carry no reliable location to satisfy a place selector.
    if (recipe.require_reported_place) return std::nullopt;
    const auto& commit = field(event, "commit");
    const auto operation = commit.str("operation");
    if (event.str("kind") != "commit" || commit.str("collection") != post_collection ||
        (operation != "create" && operation != "update" && operation != "delete"))
        return std::nullopt;
    const auto did = event.str("did");
    const auto key = commit.str("rkey");
    const auto& post = field(commit, "record");
    if (operation == "delete" && atproto_did(did) && record_key(key)) {
        EventRecord tombstone;
        tombstone.item_id = tombstone.key = "at://" + did + "/" + post_collection + "/" + key;
        tombstone.url = url_join(recipe.canonical_origin, "/profile/" + did + "/post/" + key);
        tombstone.title = "Withdrawn record";
        const auto stamp = event.integer("time_us");
        if (stamp <= 0 || stamp > 253402300799999999LL) throw std::invalid_argument("invalid withdrawal time");
        tombstone.published = parse_date(utc_iso(static_cast<double>(stamp) / 1000000));
        tombstone.collected_via = "watchlist";
        tombstone.provider = json::Value::object();
        tombstone.provider.set("time_us", stamp);
        tombstone.provider.set("operation", "delete");
        tombstone.withdrawn = true;
        return tombstone;
    }
    if (!post.is_object() || !atproto_did(did) || !record_key(key))
        throw std::invalid_argument("Jetstream post identity is invalid");
    const auto language = first_language(post);
    const auto primary = ascii_lower(language.substr(0, language.find('-')));
    if (!recipe.languages.empty() &&
        std::find(recipe.languages.begin(), recipe.languages.end(), primary) == recipe.languages.end())
        return std::nullopt;
    auto body = post.str("text");
    if (!recipe.keywords.empty()) {
        const auto folded = utf8_casefold("\n" + body);  // the incumbent has an empty AT Protocol title
        if (std::none_of(recipe.keywords.begin(), recipe.keywords.end(),
                         [&](const std::string& keyword) { return folded.find(keyword) != std::string::npos; }))
            return std::nullopt;
    }
    if (!patterns.empty() && std::none_of(patterns.begin(), patterns.end(),
                                          [&](const Regex& pattern) { return pattern.search(body).has_value(); }))
        return std::nullopt;
    EventRecord item;
    item.item_id = item.key = "at://" + did + "/" + post_collection + "/" + key;
    item.url = url_join(recipe.canonical_origin, "/profile/" + did + "/post/" + key);
    item.revision = commit.str("cid");
    item.body = std::move(body);
    item.published = parse_date(post.str("createdAt"));
    item.language = language;
    item.collected_via = "watchlist";
    item.author = json::Value::object();
    item.author.set("id", did);
    item.author.set("scope", compat::records::stream);
    const auto& reply = field(post, "reply");
    const auto& embed = field(post, "embed");
    const bool record_with_media = embed.str("$type") == compat::streams::embedded_record;
    const auto& quote = record_with_media ? field(field(embed, "record"), "record") : field(embed, "record");
    const auto quoted = reference(quote);
    item.thread = json::Value::object();
    item.thread.set("post_id", item.item_id);
    string_field(item.thread, "parent_id", reference(field(reply, "parent")));
    string_field(item.thread, "root_id", reference(field(reply, "root")));
    string_field(item.thread, "quoted_id", quoted);
    item.thread.set("post_kind", reply.is_object() && reply.size() ? "reply" : !quoted.empty() ? "quote" : "post");
    std::set<std::string> seen;
    auto link = [&](const std::string& url) {
        if (item.links.size() < 256 && is_authored_http_url(url) && seen.insert(url).second) item.links.push_back(url);
    };
    for (const auto& facet : array(post, "facets"))
        for (const auto& feature : array(facet, "features"))
            if (feature.str("$type") == compat::streams::link) link(feature.str("uri"));
    const auto& media = record_with_media ? field(embed, "media") : embed;
    link(field(media, "external").str("uri"));
    for (const auto& url : plain_http_links(item.body))
        link(url);
    item.provider = event;
    return item;
}

void atproto_profile(EventRecord& item, const json::Value& profile) {
    string_field(item.author, "handle", profile.str("handle"));
    for (const auto& [provider, wire] :
         {std::pair{"followersCount", "followers"}, {"followsCount", "following"}, {"postsCount", "posts_count"}}) {
        const auto* count = profile.find(provider);
        if (!count) continue;
        int64_t n = count->is_int() ? count->as_int() : -1;
        if (count->is_string()) {
            const auto& text = count->as_string();
            auto end = text.data() + text.size();
            const auto parsed = std::from_chars(text.data(), end, n);
            if (parsed.ec != std::errc() || parsed.ptr != end) continue;
        }
        if (n < 0) continue;
        item.author.set(wire, static_cast<long long>(n));
        if (std::string_view(wire) != "followers") continue;
        item.reach = json::Value::object();
        item.reach.set("basis", "followers");
        item.reach.set("value", static_cast<long long>(n));
    }
}

std::string atproto_writer_digest(const EventRecord& item) {
    return writer_digest(item.item_id, item.url, item.author, item.thread, item.provider);
}

json::Value atproto_delivery_checkpoint(const json::Value& wire) {
    const auto& watch = field(wire, "watch");
    if (watch.str("extraction") != "jetstream") return {};
    auto event = field(wire, "provider_record");
    event.erase("http");
    event.erase("raw");
    auto checkpoint = json::Value::object();
    checkpoint.set("watch", watch.str("watch_id"));
    checkpoint.set("key", wire.str("item_id"));
    checkpoint.set("version", static_cast<long long>(wire.integer("version")));
    checkpoint.set("digest", writer_digest(wire.str("item_id"), wire.str("url"), field(wire, "author"),
                                           field(wire, "thread"), event));
    return checkpoint;
}

}  // namespace ghn
