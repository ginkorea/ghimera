#pragma once

#include "spec.hpp"
#include "state.hpp"

namespace ghn {

// Pass a null state to validate a stopped writer's snapshot without opening native storage.
json::Value import_bluesky_state(const Spec& spec, const std::string& snapshot, State* state, double now,
                                 const std::string& shard = "");
json::Value export_bluesky_state(const Spec& spec, const std::string& snapshot, State& state, double now,
                                 const std::string& shard = "");

}  // namespace ghn
