#pragma once

#include <string>
#include <vector>

namespace ghn {
namespace strict {
class Model;
}
struct Seed;
struct Site;

struct SessionChannels {
    std::string binding, canonical_origin;
    std::vector<std::string> channels;
    int duration_seconds, rpc_per_run;
    bool audio = false;
};

void read_session_channels(strict::Model&, Seed&, bool v2);
void check_session_origin(const Site&, const Seed&, const std::string& where);
}  // namespace ghn
