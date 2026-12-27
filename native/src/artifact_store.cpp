#include "artifact_reader.hpp"
#include "util.hpp"
#include "url.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ghn::artifacts {
namespace {
struct Handle {
    int fd;
    explicit Handle(int value) : fd(value) {}
    Handle(const Handle&) = delete;
    ~Handle() {
        if (fd >= 0) close(fd);
    }
    ghn::File stream(const char* mode) {
        auto* fp = fdopen(fd, mode);
        ensure(fp, "artifact_storage_unavailable");
        fd = -1;
        return {fp, &std::fclose};
    }
};
}  // namespace
void local_read(File& f, const Value& pins, std::optional<Range> range, long long cap) {
    auto path = url_split(f.url).path;
    auto name = path.substr(path.rfind('/') + 1);
    auto root = std::getenv("GHIMERA_ARTIFACT_ROOT");
    ensure(root && *root == '/' && safe_name(name) && pins.has(name), "artifact_local_refused");
    Handle dir(open(root, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
    Handle fd(openat(dir.fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat st{};
    ensure(fd.fd >= 0 && fstat(fd.fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= cap, "artifact_local_refused");
    auto source = fd.stream("rb");
    auto bytes = read_file_at(source.get(), 0, st.st_size);
    ensure(sha256_hex(bytes) == pins.str(name), "artifact_local_digest");
    auto& r = f.got.response;
    if (range) {
        ensure(range->start + range->size <= st.st_size, "artifact_range_mismatch");
        r.headers["content-range"] = "bytes " + std::to_string(range->start) + "-" +
                                     std::to_string(range->start + range->size - 1) + "/" + std::to_string(st.st_size);
        bytes = bytes.substr(range->start, range->size);
    }
    f.got.ok = true;
    r.status = range ? 206 : 200;
    r.url = r.final_url = f.url;
    r.bytes = bytes.size();
    r.headers["content-type"] = "application/octet-stream";
    r.body = std::move(bytes);
}
}  // namespace ghn::artifacts
