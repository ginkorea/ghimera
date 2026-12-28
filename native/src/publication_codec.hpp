#pragma once

#include "publication_manifest.hpp"

namespace ghn::publication {

inline constexpr long long archive_max_rows = 65536;
inline constexpr long long archive_max_bytes = 16LL << 20;
inline constexpr long long archive_max_entries = 512;

// Boundaries come from independently trusted publication manifests.
// Keep the original UTF-8 bytes, including the newline after each row.
struct RowGroup {
    std::string delivery;
    long long sequence, rows;
    std::string jsonl;
    bool operator==(const RowGroup&) const = default;
};

bool archive_supported(const std::string& encoding);
std::string encode_rows(const std::string& encoding, const std::vector<RowGroup>& groups);
void decode_rows(const std::string& encoding, const std::string& data, long long expanded,
                 std::vector<RowGroup>& groups);

}  // namespace ghn::publication
