#pragma once

#include <functional>
#include "spec.hpp"

namespace ghn {
class Devtools;
class State;

struct DynamicCapture {
    explicit DynamicCapture(const DynamicPolicy& rules) : policy(rules) {}
    static std::string key(const std::string& scope, const std::string& url);
    bool attach(State& state, const std::string& scope, const std::string& url, const std::string& body);
    const DynamicPolicy& policy;
    json::Value trace;
    std::function<void(const json::Value&)> checkpoint;
    std::string revision, run, source;
};

json::Value dynamic_evidence(const std::string& html, const std::string& source);
std::string collect_dynamic(Devtools& browser, const std::string& session, const std::string& frame,
                            const std::string& url, std::string initial, long long limit, DynamicCapture& capture);
}  // namespace ghn
