#include "retained.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <limits>

#include "gzip_stream.hpp"
#include "private_store.hpp"
#include "util.hpp"

namespace ghn::retained {
namespace fs = std::filesystem;

namespace {
bool present(const fs::path& path) {
    struct stat info{};
    if (!::lstat(path.c_str(), &info)) {
        if (!S_ISREG(info.st_mode)) throw PrivateStoreError("invalid retained record");
        return true;
    }
    if (errno != ENOENT) throw PrivateStoreError("cannot inspect retained record");
    return false;
}
}  // namespace

bool compress(Store store) {
    const char* name;
    switch (store) {
    case Store::journal:
        name = "GHIMERA_JOURNAL_STORAGE";
        break;
    case Store::result:
        name = "GHIMERA_RESULT_STORAGE";
        break;
    case Store::outbox:
        name = "GHIMERA_OUTBOX_STORAGE";
        break;
    case Store::receipts:
        name = "GHIMERA_RECEIPT_STORAGE";
        break;
    default:
        throw PrivateStoreError("unrecognized retained store");
    }
    const auto* value = std::getenv(name);
    if (!value || std::string_view(value) == "plain") return false;
    if (std::string_view(value) == "gzip") return true;
    throw PrivateStoreError(std::string(name) + " must be plain or gzip");
}

void save(const fs::path& base, const std::string& data, bool compressed, bool replace) {
    const auto path = base.string() + (compressed ? ".gz" : "");
    if (auto existing = locate(base); existing && *existing != path)
        throw PrivateStoreError("retained record encoding changed");
    auto commit = [&](const std::string& bytes) {
        if (replace)
            write_file_atomic(path, bytes, 0600);
        else
            write_private_file_once(path, bytes);
    };
    if (compressed)
        commit(gzip_deterministic(data));
    else
        commit(data);
}

std::optional<fs::path> locate(const fs::path& base) {
    const fs::path gzip = base.string() + ".gz";
    const bool plain = present(base);
    const fs::path blocked = base.string() + ".bgz";
    if (base.filename() == "ledger.jsonl" && present(blocked)) {
        if (plain || present(gzip)) throw PrivateStoreError("conflicting retained records");
        return blocked;
    }
    if (present(gzip)) {
        if (plain) throw PrivateStoreError("conflicting retained records");
        return gzip;
    }
    return plain ? std::optional(base) : std::nullopt;
}

fs::path required(const fs::path& base) {
    if (const auto path = locate(base)) return *path;
    throw PrivateStoreError("missing retained record");
}

long long storage_limit(long long limit) {
    if (limit < 0 || limit > std::numeric_limits<long long>::max() / 2) throw PrivateStoreError("invalid record limit");
    return limit + limit / 16 + 65536;
}

Read scan_ledger(const fs::path& path, long long limit, long long max_record, const Block& visit) {
    const bool blocked = path.extension() == ".bgz";
    const auto cap = storage_limit(limit);
    std::optional<GzipReader> reader;
    if (path.extension() == ".gz") reader.emplace(limit);
    const auto allowed = (reader || blocked) ? cap : limit;
    long long remaining = allowed;
    std::string row;
    auto input = open_private_file(path, O_RDONLY | O_NONBLOCK, remaining);
    std::array<char, 65536> data;
    for (;;) {
        auto bytes = ::read(input.get(), data.data(), data.size());
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes < 0) throw DatabaseError("cannot read retained record");
        if (!bytes) break;
        if ((remaining -= bytes) < 0) throw PrivateStoreError("retained record over limit");
        std::string_view block(data.data(), static_cast<size_t>(bytes));
        if (!blocked) {
            if (reader)
                reader->accept(block, visit);
            else
                visit(block);
            continue;
        }
        while (!block.empty()) {
            if (!reader) reader.emplace(std::min(limit, max_record));
            const auto rest = reader->consume_member(block, [&](auto data) { row.append(data); });
            block.remove_prefix(block.size() - rest);
            if (!reader->complete()) break;
            if (row.empty() || row.find('\n') != row.size() - 1) throw PrivateStoreError("invalid journal block");
            visit(row);
            limit -= static_cast<long long>(row.size());
            row.clear();
            reader.reset();
        }
    }
    if (reader && !blocked) reader->finish();
    return {allowed - remaining, blocked && reader.has_value()};
}

void scan(const fs::path& path, long long limit, const Block& visit) {
    if (scan_ledger(path, limit, limit, visit).incomplete) throw PrivateStoreError("incomplete journal block");
}

std::string read(const fs::path& base, long long limit) {
    std::string result;
    scan(required(base), limit, [&](auto bytes) { result.append(bytes); });
    return result;
}

}  // namespace ghn::retained
