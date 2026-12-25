#pragma once

#include "spec.hpp"
#include "state.hpp"

namespace ghn {

json::Value import_naver_state(const Spec& spec, const std::string& database, const std::string& writer,
                              State* state, double now);
json::Value export_naver_state(const Spec& spec, const std::string& database, const std::string& writer,
                              State& state, const std::string& state_directory, const std::string& output, double now);

}  // namespace ghn
