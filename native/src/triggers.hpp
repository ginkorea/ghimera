#pragma once
#include <functional>

#include "profiles.hpp"
#include "state.hpp"

namespace ghn::profiles {

// One entry per destination profile. The reviewed fingerprint includes both
// plans, the predicate, the deployment and the expiry, never an event payload.
Value bind(const Catalog& catalog, const std::string& policy, const Value& research_policies);
Value status(State& state, const Value& rules, double now);
Value arm(const Value& rules, const Value& collection, const std::string& run_id);

// Called inside the same SQLite transaction as the evidence outbox and item version.
void observe(State& state, const Value& source, const Value& item, double now);

// A missing job has an empty phase. Only a sealed, failed or cancelled job frees a slot.
using Inspect = std::function<std::string(const std::string& mode, const std::string& id)>;
struct Denied : std::runtime_error { using std::runtime_error::runtime_error; };
using Launch = std::function<void(const Value& event)>;
void dispatch(State& state, const Value& rules, double now, const Inspect& inspect, const Launch& launch);
}  // namespace ghn::profiles
