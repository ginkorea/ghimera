#pragma once
#include <optional>
#include <string>

struct sqlite3;

namespace ghn::outbox {
// Legacy rows stay TEXT. Compressed rows are self-identifying BLOBs.
// The reader always returns the exact original serialized array.
std::optional<std::string> encode(const std::string& items);
void install(sqlite3* db);
}  // namespace ghn::outbox
