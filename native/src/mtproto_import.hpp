#pragma once

#include "spec.hpp"
#include "state.hpp"

namespace ghn {
json::Value import_mtproto_state(const Spec& spec, const std::string& snapshot, State* state, double now);
json::Value export_mtproto_state(const Spec& spec, const std::string& snapshot, State& state, double now);

}  // namespace ghn
