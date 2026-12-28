#include "compat/records.hpp"
#include "compat/mtproto.hpp"
#include "mtproto_channels.hpp"

#include <charconv>
#include <set>

#include "item.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

json::Value object(const json::Value& wire, const char* key) {
    const auto* value = wire.find(key);
    if (!value) return {};
    if (!value->is_object()) throw std::invalid_argument("invalid MTProto item block");
    return *value;
}

std::string legacy_digest(json::Value stable) {
    stable.erase("version");
    stable.erase("provenance");
    for (const auto* block : {"engagement", "reach"})
        if (auto* found = stable.find(block)) found->erase("captured_at");
    return sha256_hex(canonical_bytes(stable));
}

}  // namespace

bool mtproto_peer(const std::string& id) {
    if (id.empty() || id.front() < '1' || id.front() > '9') return false;
    int64_t number = 0;
    const auto end = id.data() + id.size();
    const auto parsed = std::from_chars(id.data(), end, number);
    return parsed.ec == std::errc() && parsed.ptr == end && number > 0;
}

std::string mtproto_cursor_scope(const std::string& watch, const std::string& site, const Seed& seed) {
    json::Array scope{watch, site, seed.url, seed.mtproto->binding};
    for (const auto& name : seed.mtproto->channels)
        scope.emplace_back(name);
    return sha256_hex(json::dump(scope));
}

EventRecord mtproto_record(const json::Value& wire, const std::string& peer, const SessionChannels& recipe,
                           SourceId owner) {
    if (wire.str("schema") != format_name("external-item/1") || SourceId{wire.str("record_source")} != owner)
        throw std::invalid_argument("invalid MTProto worker item schema");
    EventRecord event;
    event.item_id = event.key = wire.str("item_id");
    const auto prefix = peer + "/";
    if (!starts_with(event.item_id, prefix) || !mtproto_peer(event.item_id.substr(prefix.size())))
        throw std::invalid_argument("invalid MTProto worker message identity");
    event.author = object(wire, "author");
    event.thread = object(wire, "thread");
    event.community = object(wire, "community");
    event.provider = object(wire, "provider_record");
    const auto captured = parse_date(object(wire, "provenance").str("fetched_at"));
    const auto message = event.item_id.substr(prefix.size());
    const auto username = event.author.str("handle");
    static const Regex channel("\\A[A-Za-z][A-Za-z0-9_]{0,31}\\z");
    const auto* public_post = event.provider.find("post");
    if (!captured || event.author.str("id") != peer || event.author.str("scope") != compat::records::channel ||
        event.thread.str("post_id") != event.item_id || event.community.str("id") != peer ||
        !channel.search(username) || event.provider.str("_") != "Message" || !public_post || !public_post->is_bool() ||
        !public_post->as_bool() || std::to_string(event.provider.integer("id", -1)) != message)
        throw std::invalid_argument("unscoped MTProto worker message");
    event.url = url_join(recipe.canonical_origin, "/" + username + "/" + message);
    if (wire.str("url") != event.url) throw std::invalid_argument("invalid MTProto worker post URL");
    event.fetched_at = captured->epoch;
    event.body = wire.str("text");
    event.published = parse_date(wire.str("published_at"));
    event.collected_via = "watchlist";
    event.engagement = object(wire, "engagement");
    event.reach = object(wire, "reach");
    event.media = object(wire, "media");
    event.revision = legacy_digest(wire);

    event.links = plain_http_links(event.body);
    std::set<std::string> seen(event.links.begin(), event.links.end());
    auto link = [&](const std::string& url) {
        if (event.links.size() < 256 && is_authored_http_url(url) && seen.insert(url).second)
            event.links.push_back(url);
    };
    if (const auto* entities = event.provider.find("entities"); entities && entities->is_array())
        for (const auto& entity : entities->as_array()) {
            if (event.links.size() >= 256) break;
            if (entity.str("_") == "MessageEntityTextUrl") link(entity.str("url"));
        }
    if (const auto* media = event.provider.find("media"); media && media->str("_") == "MessageMediaWebPage")
        if (const auto* page = media->find("webpage"); page && page->str("_") == "WebPage") link(page->str("url"));
    return event;
}

json::Value mtproto_delivery_checkpoint(const json::Value& wire) {
    const auto* watch = wire.find("watch");
    if (!watch || watch->str("extraction") != compat::records::channel) return {};
    auto provider = object(wire, "provider_record");
    provider.erase("http");
    provider.erase("raw");
    auto legacy = json::Value::object();
    legacy.set("schema", format_name("external-item/1"));
    legacy.set("record_source", compat::records::channel);
    for (const auto* block : {"author", "thread", "engagement", "reach", "community", "media", "collected_via"})
        if (const auto* value = wire.find(block)) legacy.set(block, *value);
    legacy.set("item_id", wire.str("item_id"));
    legacy.set("url", wire.str("url"));
    legacy.set("text", provider.str("message"));
    legacy.set("title", "");
    legacy.set("language", "");
    legacy.set("published_at", provider.str("date"));
    legacy.set("provider_record", std::move(provider));

    auto checkpoint = json::Value::object();
    checkpoint.set("watch", watch->str("watch_id"));
    checkpoint.set("key", wire.str("item_id"));
    checkpoint.set("version", wire.integer("version"));
    checkpoint.set("digest", legacy_digest(std::move(legacy)));
    return checkpoint;
}

std::string mtproto_delivery_counter(const std::string& watch) {
    return compat::mtproto::item_key + watch;
}

}  // namespace ghn
