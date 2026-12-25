#pragma once

#include "spec.hpp"
#include "state.hpp"

namespace ghn {

json::Value import_first_alert_state(const Spec& spec, const std::string& bytes, State* state, double now);
json::Value export_first_alert_state(const Spec& spec, const std::string& bytes, State& state, double now);

}  // namespace ghn
