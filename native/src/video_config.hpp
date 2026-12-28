#pragma once

#include <optional>
#include "api_config.hpp"

namespace ghn {
namespace strict {
class Model;
}
struct Seed;
struct Site;

struct VideoCommentsRecipe {
    std::string threads_url, replies_url, terms_decision;
    ApiRecipe api;
    std::vector<int> offsets_seconds;
    int pages_per_visit, reply_pages_per_visit, videos_per_run, backfill_seconds, items_per_run;
    bool priority = false;
};

struct VideoFeedLayout {
    std::string field_namespace, channel_field, video_field;
    std::string video_path, channel_path;
};

struct VideoChannelRecipe {
    std::string channel_id, canonical_origin;
    std::optional<VideoCommentsRecipe> comments;
    struct VideoRecipe {
        std::string videos_url, channels_url, terms_decision;
        ApiRecipe api;
        int channel_cache_seconds = 86400, batches_per_run = 4;
        bool operator==(const VideoRecipe&) const = default;
    };
    std::optional<VideoRecipe> enrichment;
    std::optional<VideoFeedLayout> layout = {};

    std::string identity() const;
};

void read_channel_feed(strict::Model&, Seed&, bool v2);
void check_video_endpoints(const Site&, const Seed&, const std::string& where);
}  // namespace ghn
