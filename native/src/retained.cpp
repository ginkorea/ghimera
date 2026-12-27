#include "retained.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <limits>

#include "gzip_stream.hpp"
#include "private_store.hpp"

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

std::optional<fs::path> locate(const fs::path& base) {
    const fs::path gzip = base.string() + ".gz";
    const bool plain = present(base);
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

void scan(const fs::path& path, long long limit, const Block& visit) {
    if (limit < 0 || limit > std::numeric_limits<long long>::max() / 2) throw PrivateStoreError("invalid record limit");
    std::optional<GzipReader> reader;
    if (path.extension() == ".gz") reader.emplace(limit);
    // Leave room for framing and for incompressible input.
    long long remaining = reader ? limit + limit / 16 + 65536 : limit;
    auto input = open_private_file(path, O_RDONLY | O_NONBLOCK, remaining);
    std::array<char, 65536> data;
    for (;;) {
        auto bytes = ::read(input.get(), data.data(), data.size());
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes < 0) throw DatabaseError("cannot read retained record");
        if (!bytes) break;
        if ((remaining -= bytes) < 0) throw PrivateStoreError("retained record over limit");
        std::string_view block(data.data(), static_cast<size_t>(bytes));
        if (reader)
            reader->accept(block, visit);
        else
            visit(block);
    }
    if (reader) reader->finish();
}

std::string read(const fs::path& base, long long limit) {
    std::string result;
    scan(required(base), limit, [&](auto bytes) { result.append(bytes); });
    return result;
}

}  // namespace ghn::retained
