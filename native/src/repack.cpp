#include "repack.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

#include <array>
#include <cerrno>
#include <limits>
#include <set>

#include "record_json.hpp"
#include "retained.hpp"
#include "run_journal.hpp"
#include "state.hpp"
#include "util.hpp"

namespace ghn::ops {
namespace fs = std::filesystem;

namespace {
constexpr long long max_record = 1LL << 32;

void check(bool ok, const char* error) {
    if (!ok) throw PrivateStoreError(error);
}

void write_chunk(int output, std::string_view data) {
    while (!data.empty()) {
        auto n = ::write(output, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        check(n > 0, "cannot write staged evidence");
        data.remove_prefix(static_cast<size_t>(n));
    }
}

void copy_original(int input, int output, long long size) {
    std::array<char, 65536> data;
    for (long long offset = 0; offset < size;) {
        auto n = ::pread(input, data.data(), std::min<long long>(size - offset, data.size()), offset);
        if (n < 0 && errno == EINTR) continue;
        check(n > 0, "cannot read original evidence");
        write_chunk(output, {data.data(), static_cast<size_t>(n)});
        offset += n;
    }
}

void encode(const fs::path& input, int output) {
    z_stream stream{};
    check(deflateInit2(&stream, 6, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK,
          "cannot initialize gzip");
    struct End {
        z_stream& state;
        ~End() { deflateEnd(&state); }
    } end{stream};
    gz_header header{};
    header.os = 255;
    check(deflateSetHeader(&stream, &header) == Z_OK, "cannot set gzip header");
    std::array<Bytef, 65536> data;
    auto consume = [&](std::string_view input, bool final = false) {
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
        stream.avail_in = static_cast<uInt>(input.size());
        do {
            stream.next_out = data.data();
            stream.avail_out = data.size();
            int rc = deflate(&stream, final ? Z_FINISH : Z_NO_FLUSH);
            check(rc == Z_OK || (final && rc == Z_STREAM_END), "cannot compress retained record");
            write_chunk(output, {reinterpret_cast<const char*>(data.data()), data.size() - stream.avail_out});
            if (rc == Z_STREAM_END) return;
        } while (final || stream.avail_in);
    };
    retained::scan(input, max_record, consume);
    consume({}, true);
}

std::string original_hash(const fs::path& path) {
    Sha256 hash;
    retained::scan(path, max_record, [&](auto block) { check(hash.update(block), "record digest failure"); });
    return hash.finish();
}

std::string file_hash(const fs::path& path, long long bytes) {
    Descriptor file = open_private_file(path, O_RDONLY | O_NONBLOCK, bytes);
    const int copy = ::fcntl(file.get(), F_DUPFD_CLOEXEC, 0);
    check(copy >= 0, "cannot duplicate staged evidence handle");
    File input(::fdopen(copy, "rb"), std::fclose);
    if (!input) {
        ::close(copy);
        throw DatabaseError("cannot read staged evidence");
    }
    return sha256_file(input.get(), bytes);
}
}  // namespace

Repack::Repack(fs::path root, const std::string& codec) : root_(std::move(root)), codec_(codec) {
    check(codec == "gzip" || codec == "plain", "select gzip or plain retained records");
}

bool Repack::convert(const fs::path& file) const {
    const auto parent = file.parent_path();
    const auto store = parent.parent_path();
    const bool undo = file.extension() == ".gz" || file.filename() == "ledger.jsonl.bgz";
    if (undo != (codec_ == "plain")) return false;
    auto base = undo ? file.stem() : file.filename();
    std::string id;
    if (store == root_ / "runs") {
        static const std::set<std::string> records{"header.json",     "summary.json",          "ledger.jsonl",
                                                   "checkpoint.json", "research-control.json", "source-control.json"};
        if (!records.contains(base)) return false;
        id = parent.filename();
    } else if (store == root_ / "research" && parent.extension() == ".output" && base == "result.json") {
        id = parent.stem();
    } else
        return false;
    if (!valid_run_id(id)) return false;
    const auto journal = root_ / "runs" / id;
    const auto archive = root_ / "research" / (id + ".output");
    return fs::is_directory(fs::symlink_status(archive)) && fs::is_directory(fs::symlink_status(journal)) &&
           fs::is_regular_file(fs::symlink_status(archive / "receipt.json")) &&
           retained::locate(journal / "summary.json").has_value();
}

void Repack::measure(const fs::path& file, long long bytes) {
    long long estimate = bytes;
    if (convert(file)) {
        ++changed_;
        source_bytes_ += bytes;
        if (codec_ == "gzip") {
            check(bytes <= max_record, "retained record over conversion limit");
            estimate = bytes + bytes / 16 + 128;
        } else {
            estimate = 0;
            retained::scan(file, max_record, [&](auto data) { estimate += data.size(); });
        }
    }
    check(estimate <= std::numeric_limits<long long>::max() - max_bytes_ - 4096, "conversion size overflow");
    max_bytes_ += estimate + 4096;
}

void Repack::review(const fs::path& target, const std::string& source_digest, json::Value& report) {
    target_ = target;
    auto plan = ai::fields({{"schema", "ghimera.retained-layout/1"},
                            {"source", source_digest},
                            {"codec", codec_},
                            {"destination", sha256_hex(target.string())},
                            {"eligible_files", changed_},
                            {"eligible_bytes", source_bytes_},
                            {"estimated_workspace_bytes", max_bytes_}});
    const auto digest = ai::content_digest_of(plan);
    work_ = target.parent_path() / (".ghimera-repack-" + digest);
    report.set("review", std::move(plan));
    report.set("review_digest", digest);
    report.set("available_bytes", static_cast<long long>(fs::space(target.parent_path()).available));
    report.set("resumable", fs::is_directory(fs::symlink_status(work_)));
}

fs::path Repack::begin() {
    published_ = fs::exists(fs::symlink_status(target_));
    State::prepare_directory(work_, !published_, "conversion workspace");
    lock_.reset(::open(work_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    check(lock_ && !::flock(lock_.get(), LOCK_EX | LOCK_NB), "conversion workspace active");
    for (const auto& entry : fs::directory_iterator(work_))
        check(entry.path().filename() == "data" || entry.path().filename() == "member" ||
                  entry.path().filename() == "seal",
              "unexpected conversion workspace");
    if (published_) {
        // A lost acknowledgement must never turn into a merge with a second installation.
        State::prepare_directory(target_, false, "converted installation");
        check(!fs::exists(fs::symlink_status(work_ / "data")) && !fs::exists(fs::symlink_status(work_ / "member")) &&
                  fs::is_regular_file(fs::symlink_status(work_ / "seal")),
              "target exists without a pending publication");
        return target_;
    }
    // An interrupted, unpublished member is the only scratch file in this private workspace.
    auto scratch = work_ / "member";
    if (fs::exists(fs::symlink_status(scratch))) {
        State::prepare_directory(work_ / "data", false, "staged installation");
        auto file = open_private_file(scratch, O_RDONLY | O_NONBLOCK, std::numeric_limits<long long>::max());
        check(fs::remove(scratch), "cannot restart incomplete member");
    }
    State::prepare_directory(work_ / "data", true, "staged installation");
    sync_directory(work_);
    sync_directory(work_.parent_path());
    return work_ / "data";
}

void Repack::copy(const fs::path& input, const fs::path& output, const std::string& hash, int fd, long long length) {
    const bool change = convert(input);
    auto dest = output;
    const bool compress = codec_ == "gzip";
    if (change) {
        if (compress)
            dest += ".gz";
        else
            dest.replace_extension();
    }
    if (!fs::exists(fs::symlink_status(dest))) {
        const auto scratch = work_ / "member";
        Descriptor out(::open(scratch.c_str(), O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        check(bool(out), "cannot create staged member");
        if (change && compress)
            encode(input, out.get());
        else if (change)
            retained::scan(input, max_record, [&](auto block) { write_chunk(out.get(), block); });
#ifdef FICLONE
        else if (::ioctl(out.get(), FICLONE, fd) == 0)
            ++cloned_;
#endif
        else
            copy_original(fd, out.get(), length);
        check(!::fsync(out.get()), "cannot sync staged member");
        check(!::renameat2(AT_FDCWD, scratch.c_str(), AT_FDCWD, dest.c_str(), RENAME_NOREPLACE),
              "cannot seal staged member");
    } else
        ++resumed_;
    if (change) {
        auto original = compress ? hash : original_hash(input);
        check(original_hash(dest) == original, "staged record does not reproduce the original bytes");
        output_bytes_ += fs::file_size(dest);
    } else
        check(file_hash(dest, length) == hash, "staged file mismatch");
}

void Repack::publish(json::Value& report) {
    const auto seal = work_ / "seal";
    const auto expected = report.str("review_digest") + report.str("converted_sha256");
    if (!published_ && !fs::exists(fs::symlink_status(seal))) {
        const auto scratch = work_ / "member";
        Descriptor file(::open(scratch.c_str(), O_WRONLY | O_NOFOLLOW | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        check(bool(file), "cannot create conversion seal");
        write_and_sync(file.get(), expected);
        check(!::renameat2(AT_FDCWD, scratch.c_str(), AT_FDCWD, seal.c_str(), RENAME_NOREPLACE),
              "cannot seal conversion");
    }
    check(read_private_file(seal, expected.size()) == expected, "converted installation disagrees with seal");
    sync_directory(work_);
    if (!published_)
        check(!::renameat2(AT_FDCWD, (work_ / "data").c_str(), AT_FDCWD, target_.c_str(), RENAME_NOREPLACE),
              "cannot publish converted installation");
    sync_directory(work_);
    sync_directory(target_.parent_path());
    check(fs::remove(seal), "cannot clear conversion seal");
    check(fs::remove(work_), "cannot remove empty conversion workspace");
    sync_directory(target_.parent_path());
    report.set("reconciled", published_);
    if (!published_) report.set("converted_bytes", output_bytes_);
    report.set("reused_verified_files", resumed_);
    report.set("reflinked_files", cloned_);
    report.set("applied", true);
}

}  // namespace ghn::ops
