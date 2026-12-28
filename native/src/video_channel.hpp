#pragma once

#include "records.hpp"

namespace ghn {

struct ChannelFeed {
    std::vector<EventRecord> rows;
    int malformed_ids = 0, other_channels = 0, repeated_ids = 0;
};

ChannelFeed channel_feed_records(const std::string& xml, const VideoChannelRecipe& recipe);
json::Value video_channel_profile(const json::Value& row);
std::optional<EventRecord> channel_video_record(const json::Value& row, const json::Value& channel,
                                                const VideoChannelRecipe& recipe);
std::string channel_video_signature(const EventRecord& atom);
std::string channel_video_scope(const Spec& spec, const VideoChannelRecipe& recipe);
std::string video_channel_cache_scope(const VideoChannelRecipe::VideoRecipe& recipe);
std::string video_legacy_fingerprint(const EventRecord& item);
json::Value video_delivery_checkpoint(const json::Value& wire);

struct VideoCommentPage {
    std::vector<EventRecord> items;
    std::vector<std::string> incomplete_parents;
    std::string next;
};

VideoCommentPage video_comment_page(const json::Value& document, const VideoChannelRecipe& recipe,
                                    const std::string& video, const std::string& channel_name,
                                    const std::string& parent);
std::string video_comment_scope(const Spec& spec, const Site& site, const VideoChannelRecipe& recipe);
json::Value video_comment_schedule(const VideoCommentsRecipe& recipe, const EventRecord& video, double now, bool known,
                                   bool mission);

}  // namespace ghn
