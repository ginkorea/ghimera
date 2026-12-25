#pragma once

#include <span>

#include "records.hpp"
#include "rx.hpp"

namespace ghn {

bool bluesky_did(const std::string& actor);
bool bluesky_actor(const std::string& actor);
std::string bluesky_post_url(const std::string& item_id, const std::string& canonical_origin);
std::string bluesky_state_watch(const Spec& spec, const Site& site);
std::string bluesky_shard_counter(const std::string& watch);
std::string bluesky_scope(const std::string& watch, const std::string& site, const Seed& seed);
std::string bluesky_subscription(const std::string& endpoint, const std::vector<std::string>& dids, int64_t cursor);
std::optional<EventRecord> bluesky_post(const json::Value& event, const JetstreamRecipe& recipe,
                                        std::span<const Regex> patterns);
void bluesky_profile(EventRecord& item, const json::Value& profile);
std::string bluesky_writer_digest(const EventRecord& item);
json::Value bluesky_delivery_checkpoint(const json::Value& wire);

}  // namespace ghn
