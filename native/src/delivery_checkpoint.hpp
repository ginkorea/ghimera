#pragma once

#include <map>
#include <string>

#include "json.hpp"

namespace ghn {
class State;
struct SinkConfig;

namespace delivery {
struct Rule;
extern const Rule article, conversation, channel, stream, video, activity, owner_post, publisher;

// Compute rollback positions while the validated rows are available. Apply them
// in the transaction that settles the verified object and charges the quota.
class Progress {
public:
    Progress(const std::string& source, const SinkConfig& config, const json::Array& batch, const std::string& day);
    void settle(State& state, const std::string& source, const std::string& day) const;

private:
    std::string shard_;
    json::Array checkpoints_;
    std::map<std::string, int> counters_;
};

}  // namespace delivery
}  // namespace ghn
