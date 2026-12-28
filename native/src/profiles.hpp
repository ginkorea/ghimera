// Operator-installed definitions. Only compiled, immutable plans reach the scheduler.
#pragma once
#include <map>
#include "spec.hpp"

namespace ghn::profiles {
using json::Value;

constexpr long long max_source_ready_delay_ms(long long seconds) {
    return seconds > 60 ? 60000 : seconds * 1000 - 1;
}

struct Plan {
    Spec spec;
    std::string mode, revision;
    Value limits, research, sites;
    bool enabled = true;
    Value summary() const;
};

struct Catalog {
    std::map<std::string, Plan> plans;
    Value delegations = Value::object();
    Value rules = Value::object(), document;
    std::string revision;
    Value preview() const;
};

Catalog compile(const Value& document);
Value changes(const Catalog& before, const Catalog& after);
bool compatible(const Spec& before, const Spec& after);
Catalog installed(const std::string& specs_directory);
Value migrate(const Value& watch);
Value read(const std::string& path);
Value starter(const std::string& id, const std::string& url, const std::string& kind, const std::string& source);
Value command(const std::vector<std::string>& args);
}  // namespace ghn::profiles
