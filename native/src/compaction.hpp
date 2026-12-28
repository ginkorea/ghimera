#pragma once

#include <filesystem>
#include "json.hpp"

namespace ghn::ops {
// Exclusive collector/publisher leases and a complete storage audit are
// prerequisites. A review names this exact installation and policy.
void rollback_readers(const std::filesystem::path& state, const std::vector<std::string>& arguments,
                      json::Value& report);
void unpack_outbox(const std::filesystem::path& state, const std::vector<std::string>& arguments, json::Value& report);
void compact_database(const std::filesystem::path& state, const std::vector<std::string>& arguments,
                      json::Value& report);
}  // namespace ghn::ops
