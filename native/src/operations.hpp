#pragma once
#include "state.hpp"

namespace ghn::ops {
json::Value resources();
json::Value alerts(const json::Value& report);
json::Value inspect(State&, const json::Value& collection);
json::Value compact(State&, const json::Value& collection, const std::string& after, long long keep, bool apply);
void restore(json::Value& run);
}  // namespace ghn::ops
