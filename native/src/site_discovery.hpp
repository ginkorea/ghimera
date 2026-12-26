#pragma once
#include "fetch.hpp"
#include "json.hpp"
#include "policy.hpp"

namespace ghn {

struct PublishedSources {
    std::string origin;
    bool listing = false;
    std::vector<std::string> feeds, sitemaps;
};

PublishedSources discover_sources(const std::string& url, const Response& response, const Response* robots_file,
                                  const RobotsRules& robots);

namespace profiles {

// Produce a disabled catalog from one approved HTML response and its robots policy.
// No network access, configuration changes or additional permissions.
json::Value discovery_draft(json::Value draft, const std::string& id, const PublishedSources& sources);

}  // namespace profiles
}  // namespace ghn
