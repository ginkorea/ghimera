// Holds an AI's reply to the JSON Schema it was asked for: the keywords the reply shapes use, and no others.
#pragma once
#include <string>

#include "json.hpp"

namespace ghn::ai {

// "" when `value` has the shape, else what is wrong and where. The reply's own words are never repeated.
// Throws std::logic_error on a keyword it does not know, so no rule of a schema is skipped unseen.
std::string shape_fault(const json::Value& value, const json::Value& schema);

}  // namespace ghn::ai
