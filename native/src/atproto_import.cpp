#include "compat/streams.hpp"
#include "compat/records.hpp"
#include "atproto_import.hpp"

#include <climits>
#include <iterator>
#include <map>

#include "atproto_stream.hpp"
#include "dates.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

std::string writer_schema() {
    return format_name("external-collector-state/1");
}

const Site& migration_site(const Spec& spec, const std::string& shard) {
    if (spec.output().extension != RecordExtension::change_stream)
        throw std::invalid_argument("handoff requires an AT Protocol recipe");
    if (shard.empty() && spec.sites.size() != 1) throw std::invalid_argument("select an AT Protocol site with --shard");
    for (const auto& site : spec.sites) {
        if (!shard.empty() && site.site_id != shard) continue;
        if (site.seeds.size() != 1 || !site.seeds.front().atproto_stream ||
            !site.seeds.front().atproto_stream->daily_cap)
            throw std::invalid_argument("stream handoff requires a Jetstream shard with its daily_cap");
        return site;
    }
    throw std::invalid_argument("unknown AT Protocol shard");
}

struct Snapshot {
    json::Value wire;
    std::string day;
    int written;
    std::optional<int64_t> position;
    json::Value versions = json::Value::object();
};

Snapshot read_snapshot(const std::string& bytes) {
    Snapshot result;
    result.wire = json::parse(bytes);
    result.day = result.wire.str("day");
    const auto day = parse_date(result.day);
    const auto written = result.wire.integer("written_today", -1);
    auto* cursor = result.wire.find("cursor");
    if (result.wire.str("schema") != writer_schema() || !day || result.day.size() != 10 ||
        day->iso.substr(0, 10) != result.day || written < 0 || written > INT_MAX || !cursor)
        throw std::invalid_argument("invalid incumbent AT Protocol writer state");
    result.written = static_cast<int>(written);
    if (cursor->is_null()) {
        if (written != 0) throw std::invalid_argument("incumbent AT Protocol state has delivery without a cursor");
        return result;
    }
    if (!cursor->is_object() || cursor->integer("time_us", -1) < 0)
        throw std::invalid_argument("invalid incumbent AT Protocol stream cursor");
    result.position = cursor->integer("time_us");
    for (const auto& [name, value] : cursor->members())
        if (name != "time_us" && name != "_versions")
            throw std::invalid_argument("unsupported incumbent AT Protocol cursor field");
    if (auto* versions = cursor->find("_versions")) {
        if (!versions->is_object()) throw std::invalid_argument("invalid incumbent AT Protocol version history");
        result.versions = std::move(*versions);
    }
    return result;
}

std::string migration_digest(const std::string& scope, const std::string& bytes) {
    return sha256_hex(scope + "\n" + sha256_hex(bytes));
}

}  // namespace

json::Value import_atproto_state(const Spec& spec, const std::string& bytes, State* state, double now,
                                 const std::string& shard) {
    const auto& site = migration_site(spec, shard);
    const auto& seed = site.seeds.front();
    const auto watch = atproto_state_watch(spec, site);
    const auto scope = atproto_scope(watch, site.site_id, seed);
    const auto filter = spec.stream_shards ? site.site_id : "";
    const auto snapshot = read_snapshot(bytes);
    const auto digest = migration_digest(scope, bytes);
    const auto counter = atproto_shard_counter(watch);
    auto receipt = json::Value::object();
    receipt.set("schema", compat::streams::handoff);
    receipt.set("snapshot_sha256", digest);
    receipt.set("watch_id", spec.watch_id);
    if (spec.stream_shards) receipt.set("site_id", site.site_id);
    receipt.set("versions", snapshot.versions.size());
    receipt.set("day", snapshot.day);
    receipt.set("written_today", snapshot.written);
    if (snapshot.position) receipt.set("time_us", static_cast<long long>(*snapshot.position));
    receipt.set("applied", state != nullptr);
    receipt.set("replayed", false);
    auto apply = [&] {
        if (state) {
            if (const auto saved = state->control_get(compat::streams::imports, watch)) {
                if (json::parse(*saved).str("snapshot_sha256") != digest)
                    throw std::invalid_argument("this watch already imported a different AT Protocol snapshot");
                receipt.set("replayed", true);
                return;
            }
            if (state->has_items(watch) || state->control_get("jetstream_cursor", scope) ||
                state->has_pending_watch(compat::records::stream, spec.watch_id, filter) ||
                state->written_on(compat::records::stream, counter, snapshot.day))
                throw std::invalid_argument("this watch already has native AT Protocol acquisition or delivery state");
        }
        static const Regex hex("\\A[0-9a-f]{64}\\z");
        for (const auto& [id, record] : snapshot.versions.members()) {
            const auto url = atproto_post_url(id, seed.atproto_stream->canonical_origin);
            const auto hash = record.str("digest");
            const auto version = record.integer("version", -1);
            if (!record.is_object() || record.size() != 2 || !hex.search(hash) || version < 1 || version >= INT_MAX)
                throw std::invalid_argument("invalid incumbent AT Protocol version entry");
            if (state)
                state->save_item(watch, compat::streams::item_key + id, id, url, "", "",
                                 compat::streams::item_key + hash, static_cast<int>(version), now, true, false);
        }
        if (!state) return;
        if (snapshot.position) {
            auto cursor = json::Value::object();
            cursor.set("time_us", static_cast<long long>(*snapshot.position));
            cursor.set("events", json::Value::array());
            state->control_set("jetstream_cursor", scope, json::dump(cursor));
        }
        if (snapshot.written) state->add_written(compat::records::stream, counter, snapshot.day, snapshot.written);
        state->control_set(compat::streams::imports, watch, json::dump(receipt));
    };
    if (state)
        state->transaction(apply);
    else
        apply();
    return receipt;
}

json::Value export_atproto_state(const Spec& spec, const std::string& bytes, State& state, double now,
                                 const std::string& shard) {
    const auto& site = migration_site(spec, shard);
    const auto watch = atproto_state_watch(spec, site);
    const auto scope = atproto_scope(watch, site.site_id, site.seeds.front());
    auto snapshot = read_snapshot(bytes);
    const auto imported = state.control_get(compat::streams::imports, watch);
    if (!imported || json::parse(*imported).str("snapshot_sha256") != migration_digest(scope, bytes))
        throw std::invalid_argument("provide the original AT Protocol snapshot for this watch");
    if (state.has_pending_watch(compat::records::stream, spec.watch_id, spec.stream_shards ? site.site_id : ""))
        throw std::runtime_error(compat::streams::pending_rollback);

    const auto ledger = compat::streams::ledger + watch;
    auto& entries = snapshot.versions.members();
    std::map<std::string_view, size_t> original;
    for (size_t i = 0; i < entries.size(); ++i)
        original.emplace(entries[i].first, i);
    std::vector<json::Member> added;
    std::string after;
    for (;;) {
        const auto versions = state.item_versions(watch, after, 512);
        if (versions.empty()) break;
        for (const auto& [key, version] : versions) {
            constexpr std::string_view prefix = compat::streams::item_key;
            if (!key.starts_with(prefix)) throw std::runtime_error("unexpected item in the AT Protocol watch");
            const auto id = key.substr(prefix.size());
            const auto held = original.find(id);
            if (held != original.end() && entries[held->second].second.integer("version") == version) continue;
            const auto saved = state.control_get(ledger, id);
            const auto checkpoint = saved ? json::parse(*saved) : json::Value{};
            if (checkpoint.integer("version") != version || checkpoint.str("digest").empty())
                throw std::runtime_error("an acquired AT Protocol version has no acknowledged delivery");
            auto entry = json::Value::object();
            entry.set("version", version);
            entry.set("digest", checkpoint.str("digest"));
            if (held == original.end())
                added.emplace_back(id, std::move(entry));
            else
                entries[held->second].second = std::move(entry);
        }
        after = versions.back().first;
    }
    original.clear();
    entries.insert(entries.end(), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
    if (const auto cursor = state.control_get("jetstream_cursor", scope)) {
        const auto time = json::parse(*cursor).integer("time_us", -1);
        if (time < snapshot.position.value_or(0)) throw std::runtime_error("invalid native AT Protocol cursor");
        snapshot.position = time;
    }
    json::Value cursor;
    if (snapshot.position) {
        cursor = json::Value::object();
        cursor.set("time_us", static_cast<long long>(*snapshot.position));
        cursor.set("_versions", std::move(snapshot.versions));
    } else if (snapshot.versions.size()) {
        throw std::runtime_error("native AT Protocol versions have no cursor");
    }
    const auto day = utc_day(now);
    snapshot.wire.set("day", day);
    snapshot.wire.set("written_today", state.written_on(compat::records::stream, atproto_shard_counter(watch), day));
    snapshot.wire.set("cursor", std::move(cursor));
    return snapshot.wire;
}

}  // namespace ghn
