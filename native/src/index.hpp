#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "spec.hpp"

namespace ghn {

// Files named by the pointer first, followed by older windows in each named series.
struct IndexWindow { std::string url; bool named; };
std::vector<IndexWindow> index_files(const std::string& text, const Seed& seed, size_t byte_limit = 64 * 1024 * 1024);

// ZIP members are streamed in archive order. Cancellation returns no result, even after finding valid rows.
std::optional<std::vector<std::string>> index_links(
    std::string_view body, const Seed& seed, size_t decoded_limit,
    const std::function<bool(const std::string&)>& accept = {}, const std::function<bool()>& cancelled = {});

}  // namespace ghn
