#pragma once

#include "records.hpp"

namespace ghn {

// Talks only to the platform wire format. The runner owns transport and checkpoints.
std::vector<EventRecord> youtube_atom_records(const std::string& xml, const YoutubeAtomRecipe& recipe);
json::Value youtube_channel_profile(const json::Value& row);
std::optional<EventRecord> youtube_video_record(const json::Value& row, const json::Value& channel,
                                               const YoutubeAtomRecipe& recipe);
std::string youtube_video_signature(const EventRecord& atom);
std::string youtube_video_scope(const Spec& spec, const YoutubeAtomRecipe& recipe);
std::string youtube_channel_cache_scope(const YoutubeAtomRecipe::VideoRecipe& recipe);
std::string youtube_legacy_fingerprint(const EventRecord& item);
json::Value youtube_delivery_checkpoint(const json::Value& wire);

struct YoutubeCommentPage {
    std::vector<EventRecord> items;
    std::vector<std::string> incomplete_parents;
    std::string next;
};

YoutubeCommentPage youtube_comment_page(const json::Value& document, const YoutubeAtomRecipe& recipe,
                                        const std::string& video, const std::string& channel_name,
                                        const std::string& parent);
std::string youtube_channel_scope(const Spec& spec, const Site& site, const YoutubeAtomRecipe& recipe);
json::Value youtube_comment_schedule(const YoutubeCommentsRecipe& recipe, const EventRecord& video,
                                     double now, bool known, bool mission);

}  // namespace ghn
