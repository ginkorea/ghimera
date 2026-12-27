#include "artifact_reader.hpp"
#include "util.hpp"
#include "state.hpp"
#include "transfer_prefix.hpp"
#include <sys/file.h>
#include <algorithm>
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
void Session::local_read(File& f, const Value& pins, std::optional<Range> range, long long cap) {
    auto path = url_split(f.url).path;
    auto name = path.substr(path.rfind('/') + 1);
    auto root = std::getenv("GHIMERA_ARTIFACT_ROOT");
    ensure(root && *root == '/' && safe_name(name) && pins.has(name), "artifact_local_refused");
    auto& r = f.got.response;
    if (range && pinned_name == name) {
        visit.count("artifact_local_range_reuse");
    } else {
        Handle dir(open(root, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
        if (dir.fd < 0) throw Failure{"artifact_local_refused"};
        Handle fd(openat(dir.fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat st{};
        ensure(fd.fd >= 0 && fstat(fd.fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= cap,
               "artifact_local_refused");
        auto source = fd.stream("rb");
        auto bytes = read_file_at(source.get(), 0, st.st_size);
        ensure(sha256_hex(bytes) == pins.str(name), "artifact_local_digest");
        if (range) {
            pinned_name = name;
            pinned_bytes = std::move(bytes);
        } else
            r.body = std::move(bytes);
    }
    if (range) {
        ensure(range->start + range->size <= static_cast<long long>(pinned_bytes.size()), "artifact_range_mismatch");
        r.headers["content-range"] = "bytes " + std::to_string(range->start) + "-" +
                                     std::to_string(range->start + range->size - 1) + "/" +
                                     std::to_string(pinned_bytes.size());
        r.body = pinned_bytes.substr(range->start, range->size);
    }
    f.got.ok = true;
    r.status = range ? 206 : 200;
    r.url = r.final_url = f.url;
    r.bytes = r.body.size();
    r.headers["content-type"] = "application/octet-stream";
}

namespace {
int store(const char* path = nullptr) {
    if (!path) path = std::getenv("GHIMERA_ARTIFACT_STORE");
    if (!path || *path != '/') return -1;
    Handle dir(open(path, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC));
    struct stat st{};
    if (dir.fd < 0 || fstat(dir.fd, &st) || st.st_uid != geteuid() || (st.st_mode & 077)) return -1;
    int fd = dir.fd;
    dir.fd = -1;
    return fd;
}
bool regular(int fd, long long size) {
    struct stat st{};
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077) &&
           st.st_size == size;
}
}  // namespace
bool verify_reference(const Value& a, const char* directory) {
    const auto key = a.str("sha256");
    if (key.size() != 64 || !safe_name(key) || a.integer("size") <= 0) return false;
    Handle dir(store(directory));
    if (dir.fd < 0) return false;
    Handle input(openat(dir.fd, key.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (!regular(input.fd, a.integer("size"))) return false;
    try {
        return sha256_file(input.stream("rb").get(), a.integer("size")) == key;
    } catch (const std::runtime_error&) {
        return false;
    } catch (const Failure&) {
        return false;
    }
}
void download(Session& s) {
    const auto& a = s.settings;
    const auto size = a.integer("size"), chunk = a.integer("chunk_bytes");
    const auto digest = a.str("sha256");
    auto& state = s.visit.state;
    const auto id = sha256_hex(s.visit.spec.watch_id + "\n" + s.seed.url + "\n" + digest);
    const auto name = ".partial-" + id;
    Handle dir(store());
    if (dir.fd < 0) throw Failure{"artifact_storage_unavailable"};
    Handle fd(openat(dir.fd, name.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_CREAT, 0600));
    struct stat st{};
    ensure(fd.fd >= 0 && !flock(fd.fd, LOCK_EX | LOCK_NB) && !fstat(fd.fd, &st) && regular(fd.fd, st.st_size),
           "artifact_storage_unavailable");
    const bool linked = st.st_nlink != 1;
    if (linked) {
        // A crash can leave both names after publication. Never modify that inode.
        struct stat published{};
        ensure(st.st_nlink == 2 && st.st_size == size &&
                   !fstatat(dir.fd, digest.c_str(), &published, AT_SYMLINK_NOFOLLOW) && st.st_ino == published.st_ino &&
                   st.st_dev == published.st_dev,
               "artifact_storage_conflict");
    }
    auto checkpoint = parse_json(state.control_get("artifact-download", id).value_or("{}"));
    auto offset = checkpoint.integer("offset");
    auto validator = checkpoint.str("etag");
    if (offset < 0 || offset >= size || offset > st.st_size || validator.empty()) offset = 0;
    auto file = fd.stream(linked ? "rb" : "r+b");
    std::string prefix;
    if (offset && checkpoint.has("prefix")) {
        if (checkpoint.integer("chunk") != chunk || offset % chunk)
            offset = 0;
        else {
            prefix = transfer_prefix(file.get(), offset, chunk);
            if (prefix != checkpoint.str("prefix")) offset = 0;
        }
    }
    if (!offset) {
        validator.clear();
        prefix.clear();
        if (checkpoint.has("offset")) {
            state.control_erase("artifact-download", id);
            s.visit.count("artifact_checkpoint_discarded");
        }
    } else {
        if (prefix.empty() && offset % chunk == 0) prefix = transfer_prefix(file.get(), offset, chunk);
        s.visit.count("artifact_resumed");
    }
    if (!linked)
        ensure(!ftruncate(fileno(file.get()), offset) && !fseeko(file.get(), offset, SEEK_SET),
               "artifact_storage_unavailable");
    auto discard = [&](const char* reason) {
        state.control_erase("artifact-download", id);
        ensure(!unlinkat(dir.fd, name.c_str(), 0) && !fsync(dir.fd), "artifact_storage_unavailable");
        throw Failure{reason};
    };
    File piece;
    while (offset < size) {
        piece = s.fetch("", Range{offset, std::min(size - offset, chunk)});
        auto& r = piece.got.response;
        const auto etag = r.header("etag");
        if (etag.size() < 2 || etag.size() > 1024 || etag.front() != '"' || etag.back() != '"' ||
            (!validator.empty() && etag != validator) ||
            !r.header("content-range").ends_with("/" + std::to_string(size))) {
            discard("artifact_version_changed");
        }
        validator = etag;
        if (linked) {
            if (read_file_at(file.get(), offset, r.body.size()) != r.body) discard("artifact_digest_mismatch");
        } else if (fwrite(r.body.data(), 1, r.body.size(), file.get()) != r.body.size() || fflush(file.get()) ||
                   fsync(fileno(file.get())) || (!offset && fsync(dir.fd))) {
            const auto error = errno;
            if (error == ENOSPC) throw Failure{"artifact_storage_full"};
            if (error == EDQUOT) throw Failure{"artifact_storage_quota"};
            throw Failure{"artifact_storage_unavailable"};
        }
        offset += r.body.size();
        if (offset < size) {
            if (offset % chunk == 0) {
                prefix = extend_prefix(prefix, r.body);
                checkpoint.set("prefix", prefix);
                checkpoint.set("chunk", chunk);
            }
            checkpoint.set("etag", validator);
            checkpoint.set("offset", offset);
            state.control_set("artifact-download", id, json::dump(checkpoint));
        }
    }
    ensure(!fseeko(file.get(), 0, SEEK_SET), "artifact_storage_unavailable");
    if (sha256_file(file.get(), size) != digest) discard("artifact_digest_mismatch");
    // Keep the verified prefix until both the immutable file and its evidence are durable.
    // On restart the final range supplies fresh permission, validator and response metadata.
    if (!linked && linkat(dir.fd, name.c_str(), dir.fd, digest.c_str(), 0))
        ensure(errno == EEXIST && verify_reference(a), "artifact_storage_conflict");
    ensure(!fsync(dir.fd), "artifact_storage_unavailable");
    Value info = Value::object();
    info.set("schema", "ghimera.original/1");
    info.set("sha256", digest);
    info.set("size", size);
    info.set("content_type", piece.got.response.content_type());
    auto text = canonical_bytes(info);
    piece.raw = {sha256_hex(text), "application/json", text, s.visit.spec.record_source};
    piece.got.response.body = text;
    s.emit(piece, a.str("format"), "", std::move(info));
    state.control_erase("artifact-download", id);
    ensure(!unlinkat(dir.fd, name.c_str(), 0) && !fsync(dir.fd), "artifact_storage_unavailable");
}
}  // namespace ghn::artifacts
