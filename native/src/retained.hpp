#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace ghn::retained {

enum class Store { journal, result, outbox, receipts };
bool compress(Store store);
void save(const std::filesystem::path& base, const std::string& data, bool compressed, bool replace = false);

using Block = std::function<void(std::string_view)>;

// The base name is the existing canonical JSON or JSON Lines file.
// A private store contains exactly one representation of each record.
std::optional<std::filesystem::path> locate(const std::filesystem::path& base);
std::filesystem::path required(const std::filesystem::path& base);
long long storage_limit(long long limit);
struct Read {
    long long stored = 0;
    bool incomplete = false;
};
Read scan_ledger(const std::filesystem::path& path, long long limit, long long max_record, const Block& visit);
void scan(const std::filesystem::path& path, long long limit, const Block& visit);
std::string read(const std::filesystem::path& base, long long limit);

}  // namespace ghn::retained
