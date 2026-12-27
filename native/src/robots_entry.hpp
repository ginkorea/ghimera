#pragma once
#include "runner.hpp"

namespace ghn {

struct RobotsCache::Entry {
    RobotsRules rules = RobotsRules::allow_all();
    std::string status;  // read | absent | refused | wait
    std::string note;    // why it is not "read", when there is something to say
    double read_at = 0;
    bool hourly_cap = false;
};

}  // namespace ghn
