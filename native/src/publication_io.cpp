#include "publication_io.hpp"

#include <array>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "gzip_stream.hpp"

#include "private_store.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;

namespace {
File open_bounded(const fs::path& path, long long limit, long long& size) {
    require(!path.empty() && path.string().find('\0') == std::string::npos, "invalid_path");
    refuse_symlinks(path);
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    require(fd >= 0, "object_unavailable");
    File file(::fdopen(fd, "rb"), std::fclose);
    if (!file) {
        ::close(fd);
        throw Refusal("object_unavailable");
    }
    struct stat info{};
    require(!::fstat(fd, &info) && S_ISREG(info.st_mode), "invalid_file");
    require(info.st_size >= 0 && info.st_size <= limit, "object_length");
    size = info.st_size;
    return file;
}

std::string consume(std::FILE* file, long long count, const Block& visit) {
    Sha256 hash;
    std::array<char, 65536> data;
    while (count > 0) {
        size_t size = std::min<long long>(count, data.size());
        require(std::fread(data.data(), 1, size, file) == size, "object_read_failed");
        const std::string_view bytes(data.data(), size);
        require(hash.update(bytes), "object_digest_failed");
        visit(bytes);
        count -= size;
    }
    require(std::fgetc(file) == EOF && !std::ferror(file), "object_length");
    return hash.finish();
}
}  // namespace

fs::path stored_batch(const fs::path& store, const fs::path& key) {
    require(!key.empty() && key.is_relative() && key.lexically_normal() == key && *key.begin() != "..",
            "invalid_batch");
    if (*key.begin() == ".shipped" || !key.string().ends_with(".items.jsonl.gz") ||
        !fs::exists(fs::symlink_status(store / ".shipped")))
        return key;
    const auto archived = fs::path(".shipped") / key;
    refuse_symlinks(store / archived);
    if (!fs::exists(fs::symlink_status(store / archived))) return key;
    require(!fs::exists(fs::symlink_status(store / key)), "ambiguous_batch");
    return archived;
}

File open_member(const fs::path& path, long long expected) {
    long long size;
    auto file = open_bounded(path, expected, size);
    require(size == expected, "object_length");
    return file;
}

std::string bounded_read(const fs::path& path, long long limit) {
    long long size;
    auto file = open_bounded(path, limit, size);
    std::string out;
    out.reserve(size);
    consume(file.get(), size, [&](auto chunk) { out.append(chunk); });
    return out;
}

std::string read_member(const fs::path& path, long long size, const Block& visit) {
    auto file = open_member(path, size);
    return consume(file.get(), size, visit);
}

std::string read_gzip(const fs::path& path, long long size, long long expanded_limit, const Block& visit) {
    try {
        GzipReader stream(expanded_limit);
        auto hash = read_member(path, size, [&](auto chunk) { stream.accept(chunk, visit); });
        stream.finish();
        return hash;
    } catch (const GzipError& e) {
        throw Refusal(e.what());
    }
}

void read_rows(const fs::path& path, const Member& primary, const Row& visit) {
    std::string line;
    auto lines = [&](std::string_view chunk) {
        while (!chunk.empty()) {
            const auto pos = chunk.find('\n');
            auto part = chunk.substr(0, pos);
            require(line.size() + part.size() <= max_line, "line_limit");
            line.append(part);
            if (pos == std::string_view::npos) break;
            require(!line.empty() && line.back() != '\r' && utf8_sanitize(line) == line, "invalid_line");
            const auto row = json::parse(line);
            unique_fields(row);
            visit(row);
            line.clear();
            chunk.remove_prefix(pos + 1);
        }
    };
    auto hash = (primary.role == "items" || primary.role == "metadata")
                    ? read_gzip(path, primary.bytes, max_expanded, lines)
                    : read_member(path, primary.bytes, lines);
    require(line.empty() && hash == primary.sha256, "batch_mismatch");
}
}  // namespace ghn::publication
