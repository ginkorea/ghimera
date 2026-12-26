#pragma once
#include <atomic>
#include "service.hpp"

namespace ghn {

// Read-only local provider diagnostics. A provider can never authorize a fetch.
// No source URL, session, cookie, credential or challenge material crosses this boundary.
class GatewayStatus {
    ServiceWire& wire_;
    ServicePolicy local_;
    std::set<std::string> origins_;
    std::string provider_, version_, digest_;
    int limit_ = 0;
public:
    GatewayStatus(const json::Value& policy, ServiceWire& wire);
    bool covers(const std::string& url) const;
    json::Value describe() const;
    json::Value probe(std::atomic<int>& attempts, const std::function<bool()>& cancelled = {},
                      double remaining = 0) const;
};
json::Value gateway_settings(const std::string& path);

}  // namespace ghn
