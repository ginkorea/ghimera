// The parts of a recipe that say how its sites are reached: [transport] (chimera.transport/1), [[source_sessions]]
// (chimera.source-session/1) and [cadence] (ghimera.cadence/1), held to the Python core's rules. Each reader throws SpecError.
#pragma once
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn::ai {

json::Value read_transport(const json::Value& raw);
std::string transport_route(const json::Value& transport, const std::string& host);  // "direct" or "tor"

std::vector<json::Value> read_sessions(const json::Value& raw);
void check_sessions_bound(const std::vector<json::Value>& sessions);  // each has its headers in the credentials file, and no other is there
bool session_permits(const json::Value& policy, const std::string& url);
json::Value session_use(const json::Value& policy, const std::string& url);  // a SourceSessionUse record

json::Value read_cadence(const json::Value& raw);

}  // namespace ghn::ai
