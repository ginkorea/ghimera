#include "delivery_plan.hpp"

#include <algorithm>
#include <utility>

#include "atproto_stream.hpp"
#include "first_alert.hpp"
#include "spec.hpp"

namespace ghn::delivery {
namespace {

const FirstAlertRecipe* provider_feed(const Spec& spec) {
    if (spec.sites.size() != 1 || !spec.sites.front().first_alert) return nullptr;
    return &*spec.sites.front().first_alert;
}

}  // namespace

bool claim_watch(State& state, const Spec& spec) {
    const auto* feed = provider_feed(spec);
    if (!feed) return true;
    const auto owner = state.control_get("first_alert_owner", feed->provider);
    if (owner) return *owner == spec.watch_id;
    state.control_set("first_alert_owner", feed->provider, spec.watch_id);
    return true;
}

Plan configure(SinkConfig& sink, const Spec& spec, State& state, int comment_cap) {
    const auto& format = spec.output();
    Plan plan;
    plan.limit_primary = spec.publisher_limits.has_value() || std::ranges::any_of(spec.sites, [](const Site& site) {
                             return site.owner_post || std::ranges::any_of(site.seeds, [](const Seed& seed) {
                                        return seed.mtproto.has_value();
                                    });
                         });
    plan.check_first = format.extension == RecordExtension::change_stream;
    plan.site_receipts = spec.stream_shards;
    if (!sink.mission_evidence && format.extension == RecordExtension::channel_feed)
        sink.video_comment_daily_cap = comment_cap;
    const auto* feed = provider_feed(spec);
    if (!feed) return plan;
    plan.limit_primary = true;
    sink.raw_store = false;
    sink.daily_cap = sink.mission_evidence ? std::min(sink.daily_cap, feed->daily_cap) : feed->daily_cap;
    if (!sink.mission_evidence) {
        state.transaction([&] {
            if (!claim_watch(state, spec))
                throw SinkRefused("first_alert_provider_owned",
                                  "provider belongs to another standing watch in this state");
        });
        sink.outbox_shard = sink.quota_scope = first_alert_counter(feed->provider);
    }
    return plan;
}

std::map<std::string, SinkConfig> partitions(const Spec& spec, const SinkConfig& sink, bool resumable) {
    std::map<std::string, SinkConfig> queues;
    if (sink.mission_evidence && spec.stream_shards) {
        // Lead rounds can replace the active sites. Drain every pinned partition.
        for (const auto& site : spec.canonical_value.find("sites")->as_array()) {
            const auto id = site.str("site_id");
            auto& shard = queues.try_emplace(id, sink).first->second;
            shard.outbox_shard = "jetstream:" + id;
            if (resumable) shard.receipt_site_id = id;
        }
    } else if (!sink.mission_evidence) {
        for (const auto& site : spec.sites) {
            if (site.seeds.size() != 1) continue;
            const auto& stream = site.seeds.front().atproto_stream;
            if (!stream || !stream->daily_cap) continue;
            auto& shard = queues.try_emplace(site.site_id, sink).first->second;
            shard.stream_watch = atproto_state_watch(spec, site);
            shard.daily_cap = *stream->daily_cap;
            if (resumable && spec.stream_shards) shard.receipt_site_id = site.site_id;
        }
    }
    return queues;
}
}  // namespace ghn::delivery
