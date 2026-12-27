#pragma once
#include "delegation.hpp"

namespace ghn {
class State;
namespace research {
class RunService;
}
namespace delegation {
inline constexpr char archive[] = "delegation-archived";
void verify_retirement(const Value& request, const Value& collection, const Value& status, const Value& first);
Value retire(State& state, const std::string& run, const std::string& digest, bool apply, research::RunService& runs);
void admit(State& state, const Request& request, const std::string& key);
Value inspect(State& state, const std::string& run, research::RunService* runs);
Value reconcile(State& state, const std::string& run, const Value& decision);
bool advance(State& state, const profiles::Catalog& catalog, const Value& rules, research::RunService* runs,
             long long now);
}  // namespace delegation
}  // namespace ghn
