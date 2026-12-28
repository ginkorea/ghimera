#pragma once

#include "spec.hpp"

namespace ghn::watch_format {

inline constexpr char schema[] = "ghimera.watch/3";

// Expand only the authoring syntax. The existing spec parser owns defaults,
// validation, saved identities and permissions.
json::Value expand(const json::Value& watch);
void check_collectors(const json::Value& written, const Spec& effective);
json::Value convert(const std::string& input, const std::string& output);

}  // namespace ghn::watch_format
