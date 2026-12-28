#pragma once

#include <string>
#include <vector>

struct sqlite3;

namespace ghn::reader_layout {
// The caller owns the schema transaction. Read-only imports use temporary aliases.
void install(sqlite3* db, bool read_only);
const std::string& article_range();

struct Layout {
    bool current;
    std::vector<std::string> tables;
};
Layout inspect(sqlite3* db);
void rollback(sqlite3* db);
}  // namespace ghn::reader_layout
