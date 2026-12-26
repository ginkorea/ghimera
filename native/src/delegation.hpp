#pragma once
#include "profiles.hpp"

namespace ghn::delegation {
using json::Value;
struct Request {
    Value parameters;
    std::string id() const;
    bool approved(const Value& bindings, long long now) const;
    bool includes(long long published, long long observed) const;
};

Value validate(const profiles::Catalog& catalog, const std::string& name, const Value& raw);
Value bind(const profiles::Catalog& catalog, const std::string& deployment, const Value& policies);
Request resolve(const Value& bindings, const std::string& caller, const Value& selection, const std::string& key,
                long long now);
}  // namespace ghn::delegation
