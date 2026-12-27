#pragma once

#include <functional>

#include "publication_manifest.hpp"
#include "util.hpp"

namespace ghn::publication {

using Locate = std::function<std::filesystem::path(const Member&)>;
using Block = std::function<void(std::string_view)>;
using Row = std::function<void(const json::Value&)>;

File open_member(const std::filesystem::path&, long long expected);
std::string bounded_read(const std::filesystem::path&, long long limit);
std::string read_member(const std::filesystem::path&, long long limit, const Block&);
std::string read_gzip(const std::filesystem::path&, long long bytes, long long expanded_limit, const Block&);
void read_rows(const std::filesystem::path&, const Member&, const Row&);

}  // namespace ghn::publication
