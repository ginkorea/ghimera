#include "first_alert_state.hpp"

#include <climits>

#include "first_alert.hpp"
#include "pageviews.hpp"
#include "rx.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

using json::Value;

void need(bool condition, const char* detail) {
    if (!condition) throw std::invalid_argument(detail);
}

struct Snapshot {
    std::string provider, day, fingerprint;
    int written;
    Value writer, position;
    std::map<std::string, Value> versions;
};

Snapshot snapshot(const Spec& spec, const std::string& bytes) {
    need(spec.output().extension == RecordExtension::activity && spec.sites.size() == 1 &&
             spec.sites.front().first_alert.has_value(),
         "First Alert handoff requires one native provider recipe");
    const auto& plan = *spec.sites.front().first_alert;
    auto writer = json::parse(bytes);
    const auto day = writer.str("day");
    const auto epoch = parse_instant(day + "T00:00:00Z");
    const auto written = writer.integer("written_today", -1);
    need(writer.str("schema") == format_name("external-collector-state/1") && epoch && utc_day(*epoch) == day &&
             written >= 0 && written <= INT_MAX,
         "First Alert requires a valid incumbent writer checkpoint");
    auto position = Value::object();
    std::map<std::string, Value> versions;
    if (const auto* cursor = writer.find("cursor"); cursor && !cursor->is_null()) {
        const auto* saved = cursor->find("versions");
        const auto* offsets = cursor->find("position");
        need(saved && saved->is_object() && offsets && offsets->is_object() &&
                 (!offsets->size() ||
                  (plan.pageviews && offsets->size() == 1 && pageview_hour(offsets->str("next_hour")))),
             "First Alert HTTP writer cursor has incompatible versions or provider position");
        for (const auto& [id, version] : saved->members())
            need(versions.emplace(id, version).second, "First Alert checkpoint contains a duplicate event ID");
        position = *offsets;
    } else
        need(written == 0, "First Alert writer spend needs its committed version checkpoint");
    need(versions.size() <= static_cast<size_t>(plan.max_history),
         "First Alert version history exceeds the configured bound");
    const auto provider = first_alert_event_provider(plan);
    static const Regex hash(R"(\A[0-9a-f]{64}\z)");
    for (const auto& [id, version] : versions) {
        need(starts_with(id, provider + ":") && id.size() > provider.size() + 1 && py_len(id) <= 1024 &&
                 version.integer("version") >= 1 && version.integer("version") < INT_MAX &&
                 hash.search(version.str("digest")).has_value(),
             "First Alert checkpoint contains an invalid provider event version");
    }
    return {plan.provider,
            day,
            sha256_hex(spec.digest + "\n" + sha256_hex(bytes)),
            static_cast<int>(written),
            std::move(writer),
            std::move(position),
            std::move(versions)};
}

}  // namespace

json::Value import_first_alert_state(const Spec& spec, const std::string& bytes, State* state, double now) {
    const auto saved = snapshot(spec, bytes);
    auto receipt = Value::object();
    const int spend = saved.day == utc_day(now) ? saved.written : 0;
    receipt.set("schema", "ghimera.first-alert-state-import/1");
    receipt.set("provider", saved.provider);
    receipt.set("watch_id", spec.watch_id);
    receipt.set("snapshot_sha256", saved.fingerprint);
    receipt.set("events", saved.versions.size());
    receipt.set("written_today", spend);
    if (state)
        state->transaction([&] {
            if (const auto previous = state->control_get("first_alert_import", saved.provider)) {
                auto held = json::parse(*previous);
                need(held.str("snapshot_sha256") == saved.fingerprint,
                     "a different First Alert checkpoint is already imported");
                receipt = std::move(held);
                receipt.set("replayed", true);
                return;
            }
            const auto owner = state->control_get("first_alert_owner", saved.provider);
            need((!owner || *owner == spec.watch_id) && !state->has_items(spec.watch_id) &&
                     !state->has_pending_watch("first_alert", spec.watch_id) &&
                     !state->control_get("first_alert_pageviews", spec.watch_id),
                 "First Alert import requires an unused standing provider watch");
            need(state->total_written("first_alert", first_alert_counter(saved.provider)) == 0,
                 "First Alert provider already has native delivery state");
            for (const auto& [id, version] : saved.versions)
                state->save_item(spec.watch_id, id, id, "", "", "", version.str("digest"),
                                 static_cast<int>(version.integer("version")), now, true, false);
            if (spend) state->add_written("first_alert", first_alert_counter(saved.provider), saved.day, spend);
            if (saved.position.size())
                state->control_set("first_alert_pageviews", spec.watch_id, json::dump(saved.position));
            state->control_set("first_alert_import", saved.provider, json::dump(receipt));
            state->control_set("first_alert_owner", saved.provider, spec.watch_id);
        });
    return receipt;
}

json::Value export_first_alert_state(const Spec& spec, const std::string& bytes, State& state, double now) {
    auto saved = snapshot(spec, bytes);
    const auto& plan = *spec.sites.front().first_alert;
    const auto provider = first_alert_event_provider(plan);
    const auto held = state.control_get("first_alert_import", saved.provider);
    need(held && json::parse(*held).str("snapshot_sha256") == saved.fingerprint,
         "First Alert rollback requires the original import inputs");
    need(!state.has_pending_watch("first_alert", spec.watch_id),
         "settle the First Alert outbox before exporting rollback state");
    long long delivered = 0, originals = 0;
    const auto expected_originals = saved.versions.size();
    std::string after;
    for (;;) {
        const auto rows = state.item_versions(spec.watch_id, after, 500);
        if (rows.empty()) break;
        for (const auto& [key, version] : rows) {
            after = key;
            const auto found = saved.versions.find(key);
            const auto* original = found == saved.versions.end() ? nullptr : &found->second;
            const auto known = state.item(spec.watch_id, key).value();
            const auto previous = original ? original->integer("version") : 0;
            if (original) ++originals;
            if (previous == version) {
                need(original->str("digest") == known.content_sha256,
                     "First Alert original event digest changed without an acknowledged version");
                continue;
            }
            const auto proof = state.control_get("first_alert_delivery:" + spec.watch_id, key);
            need(starts_with(key, provider + ":") && version > previous && proof.has_value(),
                 "First Alert event version is missing an acknowledged delivery");
            const auto row = json::parse(*proof);
            need(row.str("key") == key && row.integer("version") == version &&
                     row.str("digest") == known.content_sha256,
                 "First Alert acquisition and delivery checkpoints disagree");
            auto updated = Value::object();
            updated.set("digest", known.content_sha256);
            updated.set("version", version);
            saved.versions.insert_or_assign(key, std::move(updated));
            delivered += version - previous;
        }
    }
    const auto ledger = "first_alert_delivery:" + spec.watch_id;
    need(originals == static_cast<long long>(expected_originals) &&
             delivered == state.total_written("first_alert", ledger),
         "First Alert rollback could not reconcile the event history");
    const auto today = utc_day(now);
    const long long spent = (saved.day == today ? saved.written : 0LL) + state.written_on("first_alert", ledger, today);
    need(spent >= 0 && spent <= INT_MAX, "First Alert rollback UTC allowance exceeds its capacity");
    if (plan.pageviews) {
        const auto checkpoint = state.control_get("first_alert_pageviews", spec.watch_id);
        if (checkpoint) {
            const auto position = json::parse(*checkpoint);
            need(!position.has("publishing"),
                 "finish the partially staged pageview hour before exporting rollback state");
            const auto next = position.str("next_hour");
            const auto hour = pageview_hour(next);
            const auto original = pageview_hour(saved.position.str("next_hour")).value_or(plan.pageviews->hourly_start);
            need(hour && *hour >= original, "First Alert rollback has invalid pageview cursor progression");
            saved.position.set("next_hour", next);
        } else
            need(!saved.position.size(), "First Alert rollback is missing the pageview cursor");
    }
    auto cursor = Value::object();
    cursor.set("position", std::move(saved.position));
    auto versions = Value::object();
    versions.members().reserve(saved.versions.size());
    for (auto& [id, version] : saved.versions)
        versions.members().emplace_back(id, std::move(version));
    cursor.set("versions", std::move(versions));
    saved.writer.set("cursor", std::move(cursor));
    saved.writer.set("day", today);
    saved.writer.set("written_today", spent);
    return saved.writer;
}

}  // namespace ghn
