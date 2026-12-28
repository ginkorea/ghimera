#include "compat/mtproto.hpp"
#include "mtproto_import.hpp"

#include <climits>
#include <iterator>
#include <map>

#include "item.hpp"
#include "mtproto_channels.hpp"
#include "names.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {
std::string handoff_scope(const Spec& spec) {
    if (spec.output().extension != RecordExtension::channel_session || spec.sites.size() != 1 ||
        spec.sites.front().seeds.size() != 1 || !spec.sites.front().seeds.front().mtproto)
        throw std::invalid_argument("MTProto handoff requires a dedicated MTProto watch");
    const auto& site = spec.sites.front();
    return mtproto_cursor_scope(spec.watch_id, site.site_id, site.seeds.front());
}

struct Snapshot {
    json::Value cursor, versions;
    std::string day;
    int written;
};

void check_cursor(const json::Value& cursor) {
    for (const auto& [peer, position] : cursor.members())
        if (!mtproto_peer(peer) || !position.is_int() || position.as_int() < 0)
            throw std::invalid_argument("invalid MTProto message cursor");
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
        throw std::invalid_argument("invalid incumbent MTProto writer state");
    auto versions = json::Value::object();
    if (auto* previous = cursor->find("_versions")) {
        if (!previous->is_object()) throw std::invalid_argument("invalid MTProto version history");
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

json::Value import_mtproto_state(const Spec& spec, const std::string& bytes, State* state, double now) {
    const auto scope = handoff_scope(spec);
    const auto& origin = spec.sites.front().seeds.front().mtproto->canonical_origin;
    const auto snapshot = read_snapshot(bytes);
    const auto digest = snapshot_digest(scope, bytes);
    auto receipt = json::Value::object();
    receipt.set("schema", compat::mtproto::handoff);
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
            if (auto prior = state->control_get(compat::mtproto::imports, spec.watch_id)) {
                if (json::parse(*prior).str("snapshot_sha256") != digest)
                    throw std::invalid_argument("this watch already imported another MTProto snapshot");
                receipt.set("replayed", true);
                return;
            }
            if (state->has_items(spec.watch_id) || state->control_get(compat::mtproto::cursor, scope) ||
                state->has_pending_watch(spec.record_source, spec.watch_id))
                throw std::invalid_argument("MTProto watch already has native acquisition or delivery state");
        }
        static const Regex hex("\\A[0-9a-f]{64}\\z");
        for (const auto& [id, row] : snapshot.versions.members()) {
            const auto slash = id.find('/');
            const auto fp = row.str("digest");
            const auto version = row.integer("version", -1);
            if (slash == std::string::npos || !mtproto_peer(id.substr(0, slash)) ||
                !mtproto_peer(id.substr(slash + 1)) || !hex.search(fp) || version < 1 || version >= INT_MAX)
                throw std::invalid_argument("invalid incumbent MTProto version entry");
            if (state)
                state->save_item(spec.watch_id, compat::mtproto::item_key + id, id, origin, "", "",
                                 compat::mtproto::item_key + fp, static_cast<int>(version), now, true, false);
        }
        if (!state) return;
        state->control_set(compat::mtproto::cursor, scope, json::dump(snapshot.cursor));
        if (snapshot.written) state->add_written(spec.record_source, kCollector, snapshot.day, snapshot.written);
        state->control_set(compat::mtproto::imports, spec.watch_id, json::dump(receipt));
    };
    if (state)
        state->transaction(apply);
    else
        apply();
    return receipt;
}

json::Value export_mtproto_state(const Spec& spec, const std::string& bytes, State& state, double now) {
    const auto scope = handoff_scope(spec);
    const auto imported = state.control_get(compat::mtproto::imports, spec.watch_id);
    if (!imported || json::parse(*imported).str("snapshot_sha256") != snapshot_digest(scope, bytes))
        throw std::invalid_argument("provide the original MTProto snapshot for this watch");
    if (state.has_pending_watch(spec.record_source, spec.watch_id))
        throw std::runtime_error(compat::mtproto::outbox_pending);
    const auto latest_cursor = state.control_get(compat::mtproto::cursor, scope);
    if (!latest_cursor) throw std::runtime_error("native MTProto cursor is missing");
    auto cursor = json::parse(*latest_cursor);
    check_cursor(cursor);
    auto snapshot = read_snapshot(bytes);
    for (const auto& [peer, position] : snapshot.cursor.members())
        if (cursor.integer(peer, -1) < position.as_int())
            throw std::runtime_error("native MTProto cursor precedes the imported snapshot");

    auto& entries = snapshot.versions.members();
    const auto ledger = compat::mtproto::ledger + spec.watch_id;
    std::map<std::string_view, size_t> baseline;
    for (size_t i = 0; i < entries.size(); ++i)
        baseline.emplace(entries[i].first, i);
    std::vector<json::Member> added;
    size_t preserved = 0;
    long long expected = 0;
    std::string after;
    for (;;) {
        const auto items = state.item_versions(spec.watch_id, after, 512);
        if (items.empty()) break;
        for (const auto& [key, version] : items) {
            if (!key.starts_with(compat::mtproto::item_key))
                throw std::runtime_error("unexpected item in the MTProto watch");
            const auto id = key.substr(std::string_view(compat::mtproto::item_key).size());
            const auto previous = baseline.find(id);
            long long initial_version = 0;
            if (previous != baseline.end()) {
                ++preserved;
                initial_version = entries[previous->second].second.integer("version");
            }
            if (version < initial_version)
                throw std::runtime_error("native MTProto version precedes the imported version");
            if (version == initial_version) continue;
            expected += version - initial_version;
            const auto acknowledged = state.control_get(ledger, id);
            const auto checkpoint = acknowledged ? json::parse(*acknowledged) : json::Value{};
            if (checkpoint.integer("version") != version || checkpoint.str("digest").empty())
                throw std::runtime_error("an acquired MTProto version has no acknowledged delivery");
            auto entry = json::Value::object();
            entry.set("version", version);
            entry.set("digest", checkpoint.str("digest"));
            if (previous == baseline.end())
                added.emplace_back(id, std::move(entry));
            else
                entries[previous->second].second = std::move(entry);
        }
        after = items.back().first;
    }
    const auto counter = mtproto_delivery_counter(spec.watch_id);
    if (preserved != entries.size() || state.total_written(spec.record_source, counter) != expected)
        throw std::runtime_error("MTProto delivery history requires reconciliation before rollback");
    baseline.clear();
    entries.insert(entries.end(), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
    cursor.set("_versions", std::move(snapshot.versions));

    auto result = json::Value::object();
    const auto day = utc_day(now);
    const long long written = static_cast<long long>(state.written_on(spec.record_source, counter, day)) +
                              (day == snapshot.day ? snapshot.written : 0);
    result.set("schema", format_name("external-collector-state/1"));
    result.set("day", day);
    result.set("written_today", written);
    result.set("cursor", std::move(cursor));
    return result;
}

}  // namespace ghn
