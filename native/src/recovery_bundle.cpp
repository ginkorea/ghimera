#include "recovery_bundle.hpp"
#include "private_store.hpp"
#include "state.hpp"
#include "transfer_prefix.hpp"
#include <sys/file.h>
#include "util.hpp"
#include <zlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <array>
#include <set>

namespace ghn::ops {
namespace fs = std::filesystem;

void Bundle::validate_layout() const {
    static const std::set<std::string> stores{"state",    "out",      "originals", "runs",
                                              "research", "delivery", "corpus",    "authority"};
    for (const auto& entry : fs::directory_iterator(root_)) {
        if (!stores.contains(entry.path().filename().string()))
            throw std::runtime_error("unexpected entry in recovery bundle");
        State::prepare_directory(entry.path().string(), false);
    }
    for (auto name : {"state", "out", "originals", "runs", "research", "authority"})
        State::prepare_directory((root_ / name).string(), false);
    if (fs::is_empty(root_ / "authority")) throw std::runtime_error("missing current authority records");
}

// Receipt destinations are immutable history. Resolve their layout inside the
// verified copy without reading the original machine's absolute paths.
fs::path Bundle::destination(const fs::path& path) {
    if (path.filename() == "out") return path.parent_path().filename() == "state" ? "state/out" : "out";
    if (path.parent_path().filename() == "missions" && path.parent_path().parent_path().filename() == "state")
        return fs::path("state/missions") / path.filename();
    throw std::runtime_error("unmapped receipt destination in recovery bundle");
}

void Bundle::item(const json::Value& row) {
    const auto* provider = row.find("provider_record");
    const auto* a = provider ? provider->find("artifact") : nullptr;
    if (!a || a->str("schema") != "ghimera.original/1") return;
    auto [it, fresh] = expected_.emplace(a->str("sha256"), a->integer("size"));
    if (it->first.size() != 64 || it->second <= 0 || (!fresh && it->second != a->integer("size")))
        throw std::runtime_error("invalid original reference");
    ++records_;
}

void Bundle::partial(const std::string& id, const json::Value& checkpoint) {
    if (id.size() != 64 || id.find_first_not_of("0123456789abcdef") != std::string::npos ||
        checkpoint.integer("offset") <= 0 || checkpoint.str("etag").empty())
        throw std::runtime_error("invalid transfer checkpoint");
    const auto name = ".partial-" + id;
    const auto file = root_ / "originals" / name;
    if (!fs::is_regular_file(fs::symlink_status(file)) ||
        fs::file_size(file) < static_cast<uintmax_t>(checkpoint.integer("offset")))
        throw std::runtime_error("missing partial transfer");
    protected_.insert(name);
    if (checkpoint.has("prefix")) {
        File input(std::fopen(file.c_str(), "rb"), std::fclose);
        if (!input || artifacts::transfer_prefix(input.get(), checkpoint.integer("offset"),
                                                 checkpoint.integer("chunk")) != checkpoint.str("prefix"))
            throw std::runtime_error("damaged partial transfer");
    }
    ++partials_;
}

void Bundle::file(const fs::path& path, const std::string& digest, long long size, int fd) {
    const auto rel = path.lexically_relative(root_);
    const auto name = path.filename().string();
    sizes_[rel.begin()->string()] += size;
    if (*rel.begin() == "originals") {
        if (path.parent_path() != root_ / "originals") throw std::runtime_error("unexpected original store directory");
        if (name.starts_with(".partial-")) {
            if (name.size() != 73 || name.find_first_not_of("0123456789abcdef", 9) != std::string::npos)
                throw std::runtime_error("unexpected partial transfer");
            transfers_[name] = {digest, size};
            return;
        }
        if (digest != name) throw std::runtime_error("private original digest mismatch");
        objects_[digest] = size;
    }
    if (!name.ends_with(".items.jsonl.gz")) return;
    if (lseek(fd, 0, SEEK_SET) != 0) throw std::runtime_error("cannot open item batch");
    const auto copy = ::dup(fd);
    auto gz = copy < 0 ? nullptr : ::gzdopen(copy, "rb");
    if (!gz && copy >= 0) close(copy);
    if (!gz) throw std::runtime_error("cannot decode item batch");
    std::unique_ptr<gzFile_s, decltype(&gzclose)> stream(gz, gzclose);
    std::array<char, 65536> block;
    std::string line;
    int n;
    while ((n = gzread(gz, block.data(), block.size())) > 0) {
        std::string_view bytes(block.data(), n);
        while (!bytes.empty()) {
            const auto end = bytes.find('\n');
            line += bytes.substr(0, end);
            if (line.size() > 64 * 1024 * 1024) throw std::runtime_error("item too large to audit");
            if (end == bytes.npos) break;
            item(json::parse(line));
            line.clear();
            bytes.remove_prefix(end + 1);
        }
    }
    if (n || !line.empty() || gzclose(stream.release()) != Z_OK) throw std::runtime_error("damaged delivery batch");
}

void Bundle::verify_required(const Bundle& source) const {
    for (const auto& [key, size] : expected_) {
        auto it = source.objects_.find(key);
        if (it == source.objects_.end() || it->second != size) throw std::runtime_error("missing private original");
    }
}

void Bundle::reclaim(json::Value& report, bool apply) const {
    const auto directory = root_ / "originals";
    long long count = 0, bytes = 0, held = 0;
    for (const auto& [name, transfer] : transfers_) {
        const auto& [hash, size] = transfer;
        // Only discard a redundant publication name. Unknown prefixes may
        // belong to a different deployment sharing this content store.
        if (protected_.contains(name) || !objects_.contains(hash) || objects_.at(hash) != size) {
            ++held;
            continue;
        }
        const auto path = directory / name;
        Descriptor lock(::open(path.c_str(), O_NOFOLLOW | O_RDONLY | O_CLOEXEC | O_NONBLOCK));
        if (!lock || flock(lock.get(), LOCK_EX | LOCK_NB)) throw std::runtime_error("partial transfer active");
        ++count;
        if (fs::hard_link_count(path) == 1) bytes += size;
        if (apply) {
            if (!fs::remove(path)) throw std::runtime_error("cannot reclaim redundant transfer");
            sync_directory(directory.string());
        }
    }
    report.set("retained_partial_files", held);
    report.set("redundant_partial_files", count);
    report.set("reclaimable_logical_bytes", bytes);
    report.set("applied", apply);
}

void Bundle::report(json::Value& report) const {
    verify_required(*this);
    auto sizes = json::Value::object();
    for (const auto& [name, bytes] : sizes_)
        sizes.set(name, bytes);
    report.set("store_bytes", sizes);
    report.set("private_objects", objects_.size());
    report.set("original_references", records_);
    report.set("partial_transfers", partials_);
}
}  // namespace ghn::ops
