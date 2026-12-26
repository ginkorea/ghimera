#pragma once
#include "fetch.hpp"
#include "json.hpp"
#include "policy.hpp"

namespace ghn::profiles {

// Produce a disabled catalog from one approved HTML response and its robots policy.
// No network access, configuration changes or additional permissions.
json::Value discover_site(json::Value draft, const std::string& id, const std::string& url,
                          const Response& response, const Response* robots_file, const RobotsRules& robots);

}  // namespace ghn::profiles
