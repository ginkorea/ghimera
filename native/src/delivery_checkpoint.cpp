#include "delivery_checkpoint.hpp"

#include "atproto_stream.hpp"
#include "first_alert.hpp"
#include "item.hpp"
#include "owner_post.hpp"
#include "publisher_state.hpp"
#include "record_contract.hpp"
#include "sink.hpp"
#include "state.hpp"
#include "mtproto_channels.hpp"
#include "util.hpp"
#include "video_channel.hpp"

namespace ghn::delivery {
namespace {

using json::Value;
using Counter = std::string (*)(const std::string&);
using Project = Value (*)(const Value&, const std::string&);
enum class Scope { standing, shard, activity };

template <Value (*project)(const Value&)> Value position(const Value& row, const std::string&) {
    return project(row);
}

std::string activity_counter(const std::string& watch) {
    return "first_alert_delivery:" + watch;
}

json::Value watch_delivery_checkpoint(const json::Value& row) {
    const auto* watch = row.find("watch");
    const auto id = row.str("item_id");
    if (!watch || id.empty() || watch->str("watch_id").empty() || watch->str("content_sha256").empty()) return {};
    auto value = json::Value::object();
    value.set("watch", watch->str("watch_id"));
    value.set("key", id);
    value.set("version", row.integer("version"));
    value.set("url", row.str("url"));
    value.set("content_sha256", watch->str("content_sha256"));
    return value;
}

json::Value forum_delivery_checkpoint(const json::Value& row) {
    const auto* conversation = row.find("conversation");
    if (!conversation || conversation->str("conversation_id") != row.str("item_id")) return {};
    return watch_delivery_checkpoint(row);
}

json::Value official_watch_delivery_checkpoint(const json::Value& row) {
    if (row.has("media_refs") || row.has("conversation")) return {};
    auto checkpoint = watch_delivery_checkpoint(row);
    if (checkpoint.is_null()) return {};
    checkpoint.set("spec_sha256", row.find("watch")->str("spec_sha256"));
    checkpoint.set("incumbent_sha256", content_digest(row.str("title"), row.str("published_at"), row.str("text")));
    return checkpoint;
}

}  // namespace

struct Rule {
    Project project;
    Counter counter = nullptr;
    Scope scope = Scope::standing;
    Counter comment_counter = nullptr;
};

const Rule article{position<official_watch_delivery_checkpoint>};
const Rule conversation{position<forum_delivery_checkpoint>};
const Rule video{position<video_delivery_checkpoint>};
const Rule stream{position<atproto_delivery_checkpoint>, nullptr, Scope::shard};
const Rule channel{position<mtproto_delivery_checkpoint>, mtproto_delivery_counter};
const Rule activity{position<first_alert_delivery_checkpoint>, activity_counter, Scope::activity};
const Rule owner_post{owner_post_delivery_checkpoint, owner_post_delivery_counter};
const Rule publisher{position<publisher_delivery_checkpoint>, publisher_delivery_counter, Scope::standing,
                     publisher_comment_delivery_counter};

Progress::Progress(const std::string& source, const SinkConfig& config, const json::Array& batch,
                   const std::string& day) {
    const auto* rule = record_contract(source).delivery;
    if (!rule && official_source(source)) rule = &article;
    if (!rule) return;
    switch (rule->scope) {
    case Scope::standing:
        if (!config.quota_scope.empty()) return;
        break;
    case Scope::shard:
        if (config.stream_watch.empty()) return;
        break;
    case Scope::activity:
        if (!starts_with(config.quota_scope, "first_alert:")) return;
        break;
    }
    for (const auto& row : batch) {
        if (rule->comment_counter && row.str("collected_via") == "comments") {
            const auto* watch = row.find("watch");
            if (watch && publisher_comment_method(watch->str("extraction")))
                ++counters_[rule->comment_counter(watch->str("watch_id"))];
        }
        auto checkpoint = rule->project(row, day);
        if (checkpoint.is_null()) continue;
        if (rule->counter) ++counters_[rule->counter(checkpoint.str("watch"))];
        checkpoints_.push_back(std::move(checkpoint));
    }
    if (rule->scope == Scope::shard) shard_ = config.stream_watch;
}

void Progress::settle(State& state, const std::string& source, const std::string& day) const {
    for (const auto& checkpoint : checkpoints_) {
        const auto kind = source + "_delivery:" + (shard_.empty() ? checkpoint.str("watch") : shard_);
        const auto key = checkpoint.str("key");
        const auto previous = state.control_get(kind, key);
        if (!previous || json::parse(*previous).integer("version") < checkpoint.integer("version"))
            state.control_set(kind, key, json::dump(checkpoint));
    }
    for (const auto& [counter, count] : counters_)
        state.add_written(source, counter, day, count);
}
}  // namespace ghn::delivery
