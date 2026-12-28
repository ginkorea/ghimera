#include "telegram.hpp"

#include <charconv>
#include <climits>
#include <iterator>
#include <map>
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
    if (!value->is_object()) throw std::invalid_argument("invalid Telegram item block");
    return *value;
}

std::string legacy_digest(json::Value stable) {
    stable.erase("version");
    stable.erase("provenance");
    for (const auto* block : {"engagement", "reach"})
        if (auto* found = stable.find(block)) found->erase("captured_at");
    return sha256_hex(canonical_bytes(stable));
}

std::string handoff_scope(const Spec& spec) {
    if (spec.output().extension != RecordExtension::channel_session || spec.sites.size() != 1 || spec.sites.front().seeds.size() != 1 ||
        !spec.sites.front().seeds.front().telegram)
        throw std::invalid_argument("Telegram handoff requires a dedicated Telegram watch");
    const auto& site = spec.sites.front();
    return telegram_cursor_scope(spec.watch_id, site.site_id, site.seeds.front());
}

struct Snapshot {
    json::Value cursor, versions;
    std::string day;
    int written;
};

void check_cursor(const json::Value& cursor) {
    for (const auto& [peer, position] : cursor.members())
        if (!telegram_peer(peer) || !position.is_int() || position.as_int() < 0)
            throw std::invalid_argument("invalid Telegram message cursor");
}

Snapshot read_snapshot(const std::string& bytes) {
    auto snapshot = json::parse(bytes);
    auto day = snapshot.str("day");
    const auto parsed = parse_date(day);
    const auto written = snapshot.integer("written_today", -1);
    auto* cursor = snapshot.find("cursor");
    if (snapshot.str("schema") != format_name("external-collector-state/1") || !parsed || day.size() != 10 ||
        parsed->iso.substr(0, 10) != day || written < 0 || written > INT_MAX || !cursor ||
        !(cursor->is_object() || (cursor->is_null() && written == 0)))
        throw std::invalid_argument("invalid incumbent Telegram writer state");
    auto versions = json::Value::object();
    if (auto* previous = cursor->find("_versions")) {
        if (!previous->is_object()) throw std::invalid_argument("invalid Telegram version history");
        versions = std::move(*previous);
        cursor->erase("_versions");
    }
    if (cursor->is_null()) *cursor = json::Value::object();
    check_cursor(*cursor);
    return {std::move(*cursor), std::move(versions), std::move(day), static_cast<int>(written)};
}

std::string snapshot_digest(const std::string& scope, const std::string& bytes) {
    return sha256_hex(scope + "\n" + sha256_hex(bytes));
}

}  // namespace

bool telegram_peer(const std::string& id) {
    if (id.empty() || id.front() < '1' || id.front() > '9') return false;
    int64_t number = 0;
    const auto end = id.data() + id.size();
    const auto parsed = std::from_chars(id.data(), end, number);
    return parsed.ec == std::errc() && parsed.ptr == end && number > 0;
}

std::string telegram_cursor_scope(const std::string& watch, const std::string& site, const Seed& seed) {
    json::Array scope{watch, site, seed.url, seed.telegram->binding};
    for (const auto& name : seed.telegram->channels) scope.emplace_back(name);
    return sha256_hex(json::dump(scope));
}

EventRecord telegram_record(const json::Value& wire, const std::string& peer, const TelegramRecipe& recipe) {
    if (wire.str("schema") != format_name("external-item/1") || wire.str("record_source") != "telegram")
        throw std::invalid_argument("invalid Telegram worker item schema");
    EventRecord event;
    event.item_id = event.key = wire.str("item_id");
    const auto prefix = peer + "/";
    if (!starts_with(event.item_id, prefix) || !telegram_peer(event.item_id.substr(prefix.size())))
        throw std::invalid_argument("invalid Telegram worker message identity");
    event.author = object(wire, "author");
    event.thread = object(wire, "thread");
    event.community = object(wire, "community");
    event.provider = object(wire, "provider_record");
    const auto captured = parse_date(object(wire, "provenance").str("fetched_at"));
    const auto message = event.item_id.substr(prefix.size());
    const auto username = event.author.str("handle");
    static const Regex channel("\\A[A-Za-z][A-Za-z0-9_]{0,31}\\z");
    const auto* public_post = event.provider.find("post");
    if (!captured || event.author.str("id") != peer || event.author.str("scope") != "telegram" ||
        event.thread.str("post_id") != event.item_id || event.community.str("id") != peer ||
        !channel.search(username) || event.provider.str("_") != "Message" ||
        !public_post || !public_post->is_bool() || !public_post->as_bool() ||
        std::to_string(event.provider.integer("id", -1)) != message)
        throw std::invalid_argument("unscoped Telegram worker message");
    event.url = url_join(recipe.canonical_origin, "/" + username + "/" + message);
    if (wire.str("url") != event.url) throw std::invalid_argument("invalid Telegram worker post URL");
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
        if (const auto* page = media->find("webpage"); page && page->str("_") == "WebPage")
            link(page->str("url"));
    return event;
}

json::Value telegram_delivery_checkpoint(const json::Value& wire) {
    const auto* watch = wire.find("watch");
    if (!watch || watch->str("extraction") != "telegram") return {};
    auto provider = object(wire, "provider_record");
    provider.erase("http");
    provider.erase("raw");
    auto legacy = json::Value::object();
    legacy.set("schema", format_name("external-item/1"));
    legacy.set("record_source", "telegram");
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

std::string telegram_delivery_counter(const std::string& watch) { return "telegram:" + watch; }

json::Value import_telegram_state(const Spec& spec, const std::string& bytes, State* state, double now) {
    const auto scope = handoff_scope(spec);
    const auto& origin = spec.sites.front().seeds.front().telegram->canonical_origin;
    const auto snapshot = read_snapshot(bytes);
    const auto digest = snapshot_digest(scope, bytes);
    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.telegram-state-import/1");
    receipt.set("snapshot_sha256", digest);
    receipt.set("watch_id", spec.watch_id);
    receipt.set("versions", snapshot.versions.size());
    receipt.set("channels", snapshot.cursor.size());
    receipt.set("day", snapshot.day);
    receipt.set("written_today", snapshot.written);
    receipt.set("applied", state != nullptr);
    receipt.set("replayed", false);
    auto apply = [&] {
        if (state) {
            if (auto prior = state->control_get("telegram_imports", spec.watch_id)) {
                if (json::parse(*prior).str("snapshot_sha256") != digest)
                    throw std::invalid_argument("this watch already imported another Telegram snapshot");
                receipt.set("replayed", true);
                return;
            }
            if (state->has_items(spec.watch_id) || state->control_get("telegram_cursor", scope) ||
                state->has_pending_watch("telegram", spec.watch_id))
                throw std::invalid_argument("Telegram watch already has native acquisition or delivery state");
        }
        static const Regex hex("\\A[0-9a-f]{64}\\z");
        for (const auto& [id, row] : snapshot.versions.members()) {
            const auto slash = id.find('/');
            const auto fp = row.str("digest");
            const auto version = row.integer("version", -1);
            if (slash == std::string::npos || !telegram_peer(id.substr(0, slash)) ||
                !telegram_peer(id.substr(slash + 1)) || !hex.search(fp) || version < 1 || version >= INT_MAX)
                throw std::invalid_argument("invalid incumbent Telegram version entry");
            if (state)
                state->save_item(spec.watch_id, "telegram:" + id, id, origin, "", "",
                                 "telegram:" + fp, static_cast<int>(version), now, true, false);
        }
        if (!state) return;
        state->control_set("telegram_cursor", scope, json::dump(snapshot.cursor));
        if (snapshot.written) state->add_written("telegram", kCollector, snapshot.day, snapshot.written);
        state->control_set("telegram_imports", spec.watch_id, json::dump(receipt));
    };
    if (state) state->transaction(apply);
    else apply();
    return receipt;
}

json::Value export_telegram_state(const Spec& spec, const std::string& bytes, State& state, double now) {
    const auto scope = handoff_scope(spec);
    const auto imported = state.control_get("telegram_imports", spec.watch_id);
    if (!imported || json::parse(*imported).str("snapshot_sha256") != snapshot_digest(scope, bytes))
        throw std::invalid_argument("provide the original Telegram snapshot for this watch");
    if (state.has_pending_watch("telegram", spec.watch_id))
        throw std::runtime_error("settle the Telegram outbox before exporting rollback state");
    const auto latest_cursor = state.control_get("telegram_cursor", scope);
    if (!latest_cursor) throw std::runtime_error("native Telegram cursor is missing");
    auto cursor = json::parse(*latest_cursor);
    check_cursor(cursor);
    auto snapshot = read_snapshot(bytes);
    for (const auto& [peer, position] : snapshot.cursor.members())
        if (cursor.integer(peer, -1) < position.as_int())
            throw std::runtime_error("native Telegram cursor precedes the imported snapshot");

    auto& entries = snapshot.versions.members();
    const auto ledger = "telegram_delivery:" + spec.watch_id;
    std::map<std::string_view, size_t> baseline;
    for (size_t i = 0; i < entries.size(); ++i) baseline.emplace(entries[i].first, i);
    std::vector<json::Member> added;
    size_t preserved = 0;
    long long expected = 0;
    std::string after;
    for (;;) {
        const auto items = state.item_versions(spec.watch_id, after, 512);
        if (items.empty()) break;
        for (const auto& [key, version] : items) {
            if (!key.starts_with("telegram:")) throw std::runtime_error("unexpected item in the Telegram watch");
            const auto id = key.substr(std::string_view("telegram:").size());
            const auto previous = baseline.find(id);
            long long initial_version = 0;
            if (previous != baseline.end()) {
                ++preserved;
                initial_version = entries[previous->second].second.integer("version");
            }
            if (version < initial_version) throw std::runtime_error("native Telegram version precedes the imported version");
            if (version == initial_version) continue;
            expected += version - initial_version;
            const auto acknowledged = state.control_get(ledger, id);
            const auto checkpoint = acknowledged ? json::parse(*acknowledged) : json::Value{};
            if (checkpoint.integer("version") != version || checkpoint.str("digest").empty())
                throw std::runtime_error("an acquired Telegram version has no acknowledged delivery");
            auto entry = json::Value::object();
            entry.set("version", version);
            entry.set("digest", checkpoint.str("digest"));
            if (previous == baseline.end()) added.emplace_back(id, std::move(entry));
            else entries[previous->second].second = std::move(entry);
        }
        after = items.back().first;
    }
    const auto counter = telegram_delivery_counter(spec.watch_id);
    if (preserved != entries.size() || state.total_written("telegram", counter) != expected)
        throw std::runtime_error("Telegram delivery history requires reconciliation before rollback");
    baseline.clear();
    entries.insert(entries.end(), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
    cursor.set("_versions", std::move(snapshot.versions));

    auto result = json::Value::object();
    const auto day = utc_day(now);
    const long long written = static_cast<long long>(state.written_on("telegram", counter, day)) +
        (day == snapshot.day ? snapshot.written : 0);
    result.set("schema", format_name("external-collector-state/1"));
    result.set("day", day);
    result.set("written_today", written);
    result.set("cursor", std::move(cursor));
    return result;
}

}  // namespace ghn
