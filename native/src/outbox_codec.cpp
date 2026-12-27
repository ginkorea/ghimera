#include "outbox_codec.hpp"
#include "gzip_stream.hpp"
#include "private_store.hpp"
#include "retained.hpp"
#include "util.hpp"

#include <sqlite3.h>

namespace ghn::outbox {
namespace {
constexpr std::string_view header = "ghimera.outbox/1\n";
constexpr size_t limit = 2 * 1024 * 1024;

std::string decode(std::string_view encoded) {
    if (encoded.size() > limit || !encoded.starts_with(header) || encoded.size() <= header.size() + 64)
        throw DatabaseError("invalid queue encoding");
    encoded.remove_prefix(header.size());
    std::string result;
    GzipReader decoder(limit);
    decoder.accept(encoded.substr(64), [&](std::string_view block) { result.append(block); });
    decoder.finish();
    if (sha256_hex(result) != encoded.substr(0, 64) || !result.starts_with('[') || !result.ends_with(']'))
        throw DatabaseError("invalid queue digest");
    return result;
}

void rows(sqlite3_context* context, int, sqlite3_value** values) noexcept {
    auto* value = values[0];
    if (sqlite3_value_type(value) == SQLITE_TEXT) {
        sqlite3_result_value(context, value);
        return;
    }
    const auto* data = static_cast<const char*>(sqlite3_value_blob(value));
    const auto size = sqlite3_value_bytes(value);
    try {
        if (!data || size <= 0) throw DatabaseError("missing queue payload");
        auto original = decode({data, static_cast<size_t>(size)});
        sqlite3_result_text64(context, original.data(), original.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
    } catch (...) {
        sqlite3_result_error(context, "invalid or unsupported outbox payload", -1);
    }
}
}  // namespace

void install(sqlite3* db) {
    const int flags = SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_DIRECTONLY;
    if (sqlite3_create_function_v2(db, "ghimera_rows", 1, flags, nullptr, rows, nullptr, nullptr, nullptr) != SQLITE_OK)
        throw DatabaseError("outbox reader unavailable");
}

std::optional<std::string> encode(const std::string& items) {
    if (items.size() < 1024 || items.size() > limit || !items.starts_with('[') || !items.ends_with(']') ||
        !retained::compress(retained::Store::outbox))
        return {};
    auto compressed = gzip_deterministic(items);
    if (compressed.size() + header.size() + 64 >= items.size()) return {};
    return std::string(header) + sha256_hex(items) + compressed;
}
}  // namespace ghn::outbox
