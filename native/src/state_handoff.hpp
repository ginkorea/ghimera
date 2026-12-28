#pragma once

#include <optional>
#include <span>
#include <string_view>

#include "json.hpp"

namespace ghn {
std::optional<json::Value> state_handoff(std::string_view command, std::span<char* const> arguments);
}  // namespace ghn
