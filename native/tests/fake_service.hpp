// A service wire for tests: answers from a function, and keeps what was asked. Nothing is contacted.
#pragma once
#include <algorithm>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "service.hpp"

struct FakeWire : ghn::ServiceWire {
    struct Call {
        ghn::ServicePolicy policy;
        ghn::ServiceRequest request;
    };
    std::function<ghn::ServiceResponse(const Call&)> answer;
    std::vector<Call> calls;
    std::mutex mu;
    ghn::ServiceResponse send(const ghn::ServicePolicy& policy, const ghn::ServiceRequest& request) override {
        {
            std::lock_guard lock(mu);
            calls.push_back({policy, request});
        }
        return answer({policy, request});
    }
    int asked(const std::string& endpoint) const {
        return static_cast<int>(std::count_if(calls.begin(), calls.end(), [&](const auto& call) { return call.policy.endpoint == endpoint; }));
    }
    static ghn::ServiceResponse json(const std::string& body, int status = 200) { return {status, body, {{"content-type", "application/json"}}}; }
};
