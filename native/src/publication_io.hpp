#pragma once

#include <functional>

#include "publication_manifest.hpp"
#include "util.hpp"

namespace ghn::publication {

using Locate = std::function<std::filesystem::path(const Member&)>;
using Block = std::function<void(std::string_view)>;
using Row = std::function<void(const json::Value&)>;

// Transfer moves a verified item batch into .shipped under the same store.
// Return its unambiguous relative key, never follow external locations.
std::filesystem::path stored_batch(const std::filesystem::path& store, const std::filesystem::path& key);
File open_member(const std::filesystem::path&, long long expected);
std::string bounded_read(const std::filesystem::path&, long long limit);
std::string read_member(const std::filesystem::path&, long long limit, const Block&);
std::string read_gzip(const std::filesystem::path&, long long bytes, long long expanded_limit, const Block&);
void read_rows(const std::filesystem::path&, const Member&, const Row&);

}  // namespace ghn::publication
