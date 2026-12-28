#pragma once

#include <optional>
#include <string>
#include <vector>

namespace ghn {
namespace strict {
class Model;
}
struct Seed;
struct Site;

struct AtprotoRecipe {
    std::string profile_url, profile_terms_decision, canonical_origin;
    std::vector<std::string> actors, languages, body_patterns, keywords;
    int lookback_seconds, events_per_run, duration_seconds, idle_seconds;
    std::optional<int> daily_cap;  // independent UTC allowance for a standing shard
    bool allow_unfiltered = false;
    bool require_reported_place = false;
};

void read_stream(strict::Model& model, Seed& seed, bool v2);
void check_stream_endpoints(const Site&, const Seed&, const std::string& where);
}  // namespace ghn
