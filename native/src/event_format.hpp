#pragma once
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ghn {
namespace strict {
class Model;
}
struct Site;
enum class EventFormat {
    hazard_feed,
    earthquake_geojson,
    connectivity,
    annotations,
    pageviews,
    edit_events,
    aircraft,
    vessels
};

struct FirstAlertRecipe {
    struct SpikeRule {
        std::string article_url;
        int baseline_windows = 0;
        long long absolute_floor = 0;
        double multiplier = 0;
        std::vector<std::pair<std::string, std::string>> pages;
    };
    struct Pageviews : SpikeRule {
        long long hourly_start = 0, max_uncompressed_bytes = 0;
    };
    struct EditStream : SpikeRule {
        int window_seconds = 0, stream_seconds = 0, max_window_events = 0;
    };
    struct Movement {
        struct Region {
            std::string name, country;
            double south, west, north, east;
            bool contains(double latitude, double longitude) const;
        };
        std::vector<Region> regions;
        std::vector<std::string> watchlist;
        double stale_seconds = 0, state_retention_seconds = 0;
        size_t max_entities = 0;
    };
    EventFormat format = EventFormat::hazard_feed;
    bool legacy = false;
    std::string provider, reference_url, credential_env;
    std::string language = "en", attribution, license;
    int daily_cap = 1000, max_history = 100000, lookback_seconds = 86400, page_size = 500, max_pages = 10;
    std::optional<Pageviews> pageviews;
    std::optional<EditStream> edit_stream;
    std::optional<Movement> movement;
    struct Maritime {
        int stream_seconds = 0, max_reports = 0;
    };
    std::optional<Maritime> maritime;
    std::vector<std::string> watchlist, languages, countries, keywords;
    std::vector<double> bbox;
};

void read_event_feed(strict::Model&, Site&, bool watch_v2);
}  // namespace ghn
