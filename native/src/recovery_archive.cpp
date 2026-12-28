#include "recovery_archive.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <vector>

namespace ghn::ops {
namespace {
namespace fs = std::filesystem;

constexpr std::string_view signature = "ghimera.private-archive/1\n";
constexpr auto member = "snapshot.gz";
constexpr long long limit = 1LL << 50;
constexpr size_t max_depth = 64;

void require(bool ok, const char* why = "invalid private archive") {
    if (!ok) throw PrivateStoreError(why);
}

File stream(int fd, const char* mode) {
    require(fd >= 0, "cannot open private archive member");
    File file(::fdopen(fd, mode), std::fclose);
    if (!file) ::close(fd);
    require(file != nullptr, "cannot open private archive stream");
    return file;
}

File create(const fs::path& path) {
    return stream(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600), "wb");
}

void seal(File& file) {
    require(!::fsync(::fileno(file.get())) && !std::fclose(file.release()), "cannot seal private archive member");
}

void valid_name(const std::string& name) {
    require(!name.empty() && name.size() <= 255 && name != "." && name != ".." && name.find('/') == std::string::npos &&
                name.find('\0') == std::string::npos,
            "invalid archive member name");
}

// One gzip member. D name NUL opens a directory, E closes it. F name NUL
// decimal-size NUL is followed by exactly that many bytes. Z closes the root.
// Hash the same names, boundaries and file digests as a directory inventory.
class Decoder {
    enum class State { magic, tag, name, size, body, done };
    struct Directory {
        fs::path path;
        std::string previous;
    };
    State state_ = State::magic;
    std::vector<Directory> directories_;
    bool directory_ = false;
    std::string field_;
    Sha256 tree_;
    std::optional<Sha256> content_;
    File file_{nullptr, std::fclose};
    long long remaining_ = 0;
    ArchiveProof proof_;

    void sync() {
        const auto& path = directories_.back().path;
        if (!path.empty()) sync_directory(path);
    }

    void tag(char value) {
        if (value == 'Z') {
            require(directories_.size() == 1);
            sync();
            state_ = State::done;
        } else if (value == 'E') {
            require(directories_.size() > 1 && tree_.update("E"));
            sync();
            directories_.pop_back();
        } else {
            require(value == 'D' || value == 'F');
            directory_ = value == 'D';
            state_ = State::name;
        }
    }

    void named() {
        valid_name(field_);
        auto& current = directories_.back();
        require(current.previous < field_, "unordered or duplicate archive entry");
        current.previous = field_;
        require(tree_.update(std::to_string(field_.size()) + ":" + field_) && tree_.update(directory_ ? "D" : "F"));
        if (directory_) {
            require(directories_.size() <= max_depth, "archive directory depth exceeded");
            fs::path path;
            if (!current.path.empty()) {
                path = current.path / field_;
                require(!::mkdir(path.c_str(), 0700), "cannot create private archive directory");
            }
            directories_.push_back({std::move(path), {}});
            proof_.restore_bytes += 4096;
            state_ = State::tag;
        } else {
            state_ = State::size;
        }
    }

    void complete_file() {
        if (file_) seal(file_);
        require(tree_.update(content_->finish()));
        content_.reset();
        ++proof_.files;
        state_ = State::tag;
    }

    void sized() {
        const auto* end = field_.data() + field_.size();
        const auto parsed = std::from_chars(field_.data(), end, remaining_);
        require(parsed.ec == std::errc{} && parsed.ptr == end && remaining_ >= 0 &&
                    field_ == std::to_string(remaining_) && remaining_ <= limit - proof_.bytes,
                "invalid archive file length");
        const auto& current = directories_.back();
        if (!current.path.empty()) file_ = create(current.path / current.previous);
        content_.emplace();
        proof_.bytes += remaining_;
        proof_.restore_bytes += (remaining_ + 4095) / 4096 * 4096;
        state_ = State::body;
        if (!remaining_) complete_file();
    }

public:
    explicit Decoder(const fs::path& stage) { directories_.push_back({stage, {}}); }

    void accept(std::string_view block) {
        while (!block.empty()) {
            switch (state_) {
            case State::magic:
                require(block.front() == signature[field_.size()], "unsupported private archive format");
                field_ += block.front();
                block.remove_prefix(1);
                if (field_.size() == signature.size()) {
                    field_.clear();
                    state_ = State::tag;
                }
                break;
            case State::tag:
                tag(block.front());
                block.remove_prefix(1);
                break;
            case State::name:
            case State::size: {
                const auto length = std::min(block.find('\0'), block.size());
                require(length + field_.size() <= (state_ == State::name ? 255 : 19));
                field_.append(block.substr(0, length));
                block.remove_prefix(length);
                if (block.empty()) break;
                block.remove_prefix(1);
                if (state_ == State::name)
                    named();
                else
                    sized();
                field_.clear();
                break;
            }
            case State::body: {
                const auto length = std::min(static_cast<size_t>(remaining_), block.size());
                const auto bytes = block.substr(0, length);
                require(content_->update(bytes));
                if (file_) write_all(::fileno(file_.get()), bytes);
                block.remove_prefix(length);
                remaining_ -= length;
                if (!remaining_) complete_file();
                break;
            }
            case State::done:
                throw PrivateStoreError("unexpected private archive trailer");
            }
        }
    }

    ArchiveProof finish() {
        require(state_ == State::done, "incomplete private archive");
        proof_.tree_sha256 = tree_.finish();
        return proof_;
    }
};
}  // namespace

ArchiveWriter::ArchiveWriter(const fs::path& stage)
    : stage_(stage), file_(create(stage / member)), gzip_([this](auto block) {
          require(digest_.update(block));
          write_all(::fileno(file_.get()), block);
      }) {
    gzip_.append(signature);
}

void ArchiveWriter::enter(const std::string& name) {
    valid_name(name);
    require(++depth_ <= max_depth, "archive directory depth exceeded");
    gzip_.append("D" + name + '\0');
}

void ArchiveWriter::leave() {
    require(depth_ > 0);
    --depth_;
    gzip_.append("E");
}

std::string ArchiveWriter::file(const std::string& name, std::FILE* input, long long bytes) {
    valid_name(name);
    require(bytes >= 0 && bytes <= limit);
    gzip_.append("F" + name + '\0' + std::to_string(bytes) + '\0');
    Sha256 sha;
    read_exact(input, bytes, [&](auto data) {
        require(sha.update(data));
        gzip_.append(data);
    });
    return sha.finish();
}

std::string ArchiveWriter::finish() {
    require(!depth_);
    gzip_.append("Z");
    gzip_.finish();
    seal(file_);
    sync_directory(stage_);
    return digest_.finish();
}

ArchiveProof read_archive(const fs::path& archive, const std::string& expected, const fs::path& stage) {
    check_private_directory(archive);
    const auto path = archive / member;
    for (const auto& entry : fs::directory_iterator(archive))
        require(entry.path() == path, "unexpected private archive member");
    auto descriptor = open_private_file(path, O_RDONLY | O_NONBLOCK, limit);
    struct stat info{};
    require(!::fstat(descriptor.get(), &info));
    auto input = stream(::fcntl(descriptor.get(), F_DUPFD_CLOEXEC, 0), "rb");
    // Authenticate the compressed representation against the operator's pin
    // before inflating. Hash the same descriptor again while consuming it.
    require(sha256_file(input.get(), info.st_size) == expected, "private archive digest mismatch");
    Decoder decoder(stage);
    GzipReader gzip(limit);
    Sha256 sha;
    read_exact(input.get(), info.st_size, [&](auto block) {
        require(sha.update(block));
        gzip.accept(block, [&](auto data) { decoder.accept(data); });
    });
    gzip.finish();
    require(sha.finish() == expected, "private archive changed during readback");
    auto proof = decoder.finish();
    proof.stored = info.st_size;
    proof.allocated = info.st_blocks * 512;
    return proof;
}
}  // namespace ghn::ops
