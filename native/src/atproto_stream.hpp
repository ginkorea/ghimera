#pragma once

#include <span>

#include "records.hpp"
#include "rx.hpp"

namespace ghn {

bool atproto_did(const std::string& actor);
bool atproto_actor(const std::string& actor);
std::string atproto_post_url(const std::string& item_id, const std::string& canonical_origin);
std::string atproto_state_watch(const Spec& spec, const Site& site);
std::string atproto_shard_counter(const std::string& watch);
std::string atproto_scope(const std::string& watch, const std::string& site, const Seed& seed);
std::string atproto_subscription(const std::string& endpoint, const std::vector<std::string>& dids, int64_t cursor);
std::optional<EventRecord> atproto_post(const json::Value& event, const AtprotoRecipe& recipe,
                                        std::span<const Regex> patterns);
void atproto_profile(EventRecord& item, const json::Value& profile);
std::string atproto_writer_digest(const EventRecord& item);
json::Value atproto_delivery_checkpoint(const json::Value& wire);

}  // namespace ghn
