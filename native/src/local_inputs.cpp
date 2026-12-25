#include "local_inputs.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <set>

#include "docx.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "refusals.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "util.hpp"

namespace ghn {
namespace {

bool plain_path(const std::string& path) {  // absolute, with no "..", "." or empty parts
    if (path.size() < 2 || path[0] != '/') return false;
    const auto parts = split(path.substr(1), '/');
    return std::none_of(parts.begin(), parts.end(), [](const auto& part) { return part.empty() || part == "." || part == ".."; });
}

[[noreturn]] void failed(const std::string& why) { throw GhimeraRefused("local_input_failed", why); }

class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {}
    ~Descriptor() { if (fd_ >= 0) ::close(fd_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return fd_; }
    void replace(int fd) { ::close(fd_); fd_ = fd; }

private:
    int fd_;
};

}  // namespace

std::vector<LocalDocument> read_local_documents(const json::Value& list, const std::string& where) {
    if (!list.is_array() || !list.size()) strict::refuse(where, "is a list of tables with path, sha256 and content_type");
    static const Regex digest(R"(\A[0-9a-f]{64}\z)");
    std::vector<LocalDocument> out;
    std::set<std::string> seen;
    for (const auto& one : list.as_array()) {
        strict::Model m(one, where + "[" + std::to_string(out.size()) + "]");
        LocalDocument d{m.str("path", "", true), m.str("sha256", "", true), m.literal("content_type", "", {"application/pdf", docs::kDocxType}, true)};
        m.finish();
        if (!plain_path(d.path)) strict::refuse(m.where() + ".path", "is an absolute path without ..");
        if (!digest.search(d.sha256) || !seen.insert(d.sha256).second) strict::refuse(m.where() + ".sha256", "is the file's SHA-256 in small letters, each file once");
        out.push_back(std::move(d));
    }
    return out;
}

LocalInputs::LocalInputs(const json::Value& raw) {
    refuse_removed(raw, "local_inputs", "local_inputs");
    try { policy_ = record::read("LocalInputConfig", raw); }
    catch (const record::RecordError& e) { throw SpecError(e.what()); }
    std::set<std::string> seen;
    for (const auto& root : policy_.find("allowed_roots")->as_array())
        if (!plain_path(root.as_string()) || !seen.insert(root.as_string()).second) strict::refuse("local_inputs.allowed_roots", "holds distinct absolute folders, not / itself");
}

bool LocalInputs::permits(const std::string& path) const {
    const auto& roots = policy_.find("allowed_roots")->as_array();
    return plain_path(path) && std::any_of(roots.begin(), roots.end(), [&](const auto& root) { return starts_with(path, root.as_string() + "/"); });
}

LocalInputs::Snapshot LocalInputs::read(const LocalDocument& document) const {
    if (!permits(document.path)) failed("the file is not under local_inputs.allowed_roots");
    // Each folder on the way is opened by itself and never through a link, so that none can be swapped in between.
    auto parts = split(document.path.substr(1), '/');
    const auto name = parts.back();
    parts.pop_back();
    Descriptor at(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (const auto& part : parts) {
        const int next = ::openat(at.get(), part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) failed("a folder on the way to the file does not open, or is a link");
        at.replace(next);
    }
    const int fd = ::openat(at.get(), name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    File file(fd < 0 ? nullptr : ::fdopen(fd, "rb"), std::fclose);
    struct stat before{}, after{};
    if (!file || ::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0) failed("the file is not there, is empty, or is a link or no ordinary file");
    const auto most = policy_.integer("max_input_bytes");
    if (before.st_size > most) throw GhimeraRefused("bound_exceeded", bound_detail("local_inputs.max_input_bytes", static_cast<double>(before.st_size), static_cast<double>(most)));
    Snapshot out;
    out.bytes = read_file_at(file.get(), 0, static_cast<size_t>(before.st_size));
    const auto same_time = [](const timespec& a, const timespec& b) { return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec; };
    if (::fstat(fd, &after) != 0 || out.bytes.size() != static_cast<size_t>(before.st_size) || before.st_size != after.st_size || !same_time(before.st_mtim, after.st_mtim) || !same_time(before.st_ctim, after.st_ctim))
        failed("the file changed while it was read");
    if (sha256_hex(out.bytes) != document.sha256) failed("the file is not the one that was named: its SHA-256 differs");
    out.evidence = record::read("LocalInputEvidence", ai::fields({{"schema", "ghimera.local-input-evidence/1"}, {"source_id", document.address()}, {"sha256", document.sha256}, {"size_bytes", out.bytes.size()},
                                                                  {"content_type", document.content_type}, {"policy_digest", record::digest(policy_)}, {"reader_revision", "bounded-local-file/1"}}));
    return out;
}

}  // namespace ghn
