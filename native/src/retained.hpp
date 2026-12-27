#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace ghn::retained {

using Block = std::function<void(std::string_view)>;

// The base name is the existing canonical JSON or JSON Lines file.
// A private store contains exactly one representation of each record.
std::optional<std::filesystem::path> locate(const std::filesystem::path& base);
std::filesystem::path required(const std::filesystem::path& base);
void scan(const std::filesystem::path& path, long long limit, const Block& visit);
std::string read(const std::filesystem::path& base, long long limit);

}  // namespace ghn::retained
