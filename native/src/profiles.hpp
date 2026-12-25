// Operator-installed definitions. Only compiled, immutable plans reach the scheduler.
#pragma once
#include <map>
#include "spec.hpp"

namespace ghn::profiles {
using json::Value;

struct Plan {
    Spec spec;
    std::string mode, revision;
    Value limits, research, sites;
    Value summary() const;
};

struct Catalog {
    std::map<std::string, Plan> plans;
    Value rules = Value::object();
    Value preview() const;
};

Catalog compile(const Value& document);
Catalog installed(const std::string& specs_directory);
Value migrate(const Value& watch);
Value read(const std::string& path);
Value command(const std::vector<std::string>& args);
}  // namespace ghn::profiles
