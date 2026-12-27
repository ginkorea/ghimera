#include "recovery_bundle.hpp"
#include "credentials.hpp"
#include "delegated_evidence.hpp"
#include "private_store.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research_check.hpp"
#include "retained.hpp"
#include "result_archive.hpp"
#include "state.hpp"
#include "transfer_prefix.hpp"
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include "util.hpp"
#include <zlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <algorithm>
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
}

void Bundle::expect_return(const std::string& run, const json::Value& receipt) {
    if (!valid_run_id(run) || !returns_.emplace(run, ai::content_digest_of(receipt)).second)
        throw std::runtime_error("invalid archived delegation");
}

// Use only the paths in this installation, never directories from an old recipe.
bool Bundle::verify_research(const fs::path& path) const {
    const auto ext = path.extension();
    const auto id = path.stem().string();
    const auto folder = root_ / "research";
    if (ext == ".output" && fs::exists(path / "receipt.json") && !fs::is_regular_file(folder / (id + ".json")) &&
        !fs::is_regular_file(folder / (id + ".retired")))
        throw std::runtime_error("missing research manifest");
    if (ext != ".json" && ext != ".retired" && ext != ".prepared" && ext != ".refused") return false;
    if (!valid_run_id(id)) throw std::runtime_error("invalid research manifest name");
    for (const auto* suffix : {".json", ".retired", ".prepared", ".refused"}) {
        const auto other = folder / (id + suffix);
        if (other != path && fs::exists(fs::symlink_status(other)))
            throw std::runtime_error("conflicting research job manifests");
    }
    constexpr long long most = 1LL << 32;  // Same envelope as offline research --check.
    const auto job = record::parse("CollectionJob", read_private_file(path, most));
    if (job.str("run_id") != id || (ext == ".retired" && job.str("phase") != "completed") ||
        ((ext == ".prepared" || ext == ".refused") && job.str("phase") != "queued"))
        throw std::runtime_error("inconsistent research manifest");
    const auto request = record::parse("ResearchRequest", read_private_file(folder / (id + ".request"), most));
    if (const auto proof = returns_.find(id); proof != returns_.end()) {
        const auto* evidence = request.find("delegation");
        if (ext != ".retired" || !evidence || ai::content_digest_of(delegation::summary(*evidence)) != proof->second)
            throw std::runtime_error("archived return mismatch");
    }
    const auto question = ai::content_digest_of(request);
    if (record::given(job, "request_sha256") && job.str("request_sha256") != question)
        throw std::runtime_error("changed research request");
    const auto profile = folder / (id + ".profile");
    if (request.has("delegation") || fs::exists(profile)) {
        const auto frozen = research::Recipe::read(json::parse(read_private_file(profile, most)));
        if (record::digest(frozen.record) != job.str("recipe_sha256"))
            throw std::runtime_error("changed research profile");
    }
    const auto output = folder / (id + ".output");
    const auto finished = record::given(job, "archive");
    if (!finished && job.str("phase") == "completed") throw std::runtime_error("missing archive receipt");
    if (!finished && !fs::exists(output / "receipt.json")) return false;
    const auto sealed = research::read_archive(output, most);
    if (sealed.receipt.str("run_id") != id || (finished && sealed.receipt != *job.find("archive")))
        throw std::runtime_error("changed research receipt");
    const auto reservation = record::parse("ArchiveReservation", read_private_file(output / "reservation.json", most));
    if (reservation.str("request_sha256") != question || reservation.str("config_sha256") != job.str("recipe_sha256"))
        throw std::runtime_error("changed research reservation");
    if (record::given(job, "checkpoint")) {
        const auto& check = *job.find("checkpoint");
        const auto journal = root_ / "runs" / id;
        check_private_directory(journal);
        const auto size = check.integer("size_bytes");
        const auto bytes = retained::read(journal / "checkpoint.json", size);
        if (check.str("run_id") != id || static_cast<long long>(bytes.size()) != size ||
            sha256_hex(bytes) != check.str("sha256"))
            throw std::runtime_error("changed research checkpoint");
    }
    research::check_retained(id, request, sealed.result, root_ / "runs", root_ / "originals");
    return true;
}

void Bundle::raw_link(const fs::path& directory, const json::Value& row) {
    const auto* provider = row.find("provider_record");
    const auto* raw = provider ? provider->find("raw") : nullptr;
    if (!raw || !record::given(*raw, "key")) return;
    const fs::path key(raw->str("key"));
    const auto digest = raw->str("sha256");
    const auto name = key.filename().string();
    if (key.empty() || key.is_absolute() || key.string().find('\0') != std::string::npos ||
        key.lexically_normal() != key || *key.begin() == ".." ||
        std::find(key.begin(), key.end(), "raw") == key.end() || digest.size() != 64 ||
        digest.find_first_not_of("0123456789abcdef") != std::string::npos || !name.starts_with(digest + ".") ||
        !name.ends_with(".gz"))
        throw std::runtime_error("invalid raw evidence key");
    // The inventory verifies each raw body's digest. Require the exact local
    // path too, including for batches whose run history has been retired.
    auto path = directory / key;
    if (path != last_raw_) {
        if (!fs::is_regular_file(fs::symlink_status(path))) throw std::runtime_error("missing raw evidence");
        last_raw_ = std::move(path);
    }
    ++checked_raw_;
}

void Bundle::file(const fs::path& path, const std::string& digest, long long size, long long blocks, int fd) {
    const auto rel = path.lexically_relative(root_);
    const auto name = path.filename().string();
    auto& store = stores_[rel.begin()->string()];
    store.logical += size;
    store.allocated += blocks * 512;
    ++store.files;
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
    fs::path directory;
    if (*rel.begin() == "out")
        directory = root_ / "out";
    else if (const auto location = rel.lexically_relative("state"); !location.empty() && *location.begin() == "out")
        directory = root_ / "state/out";
    else if (auto mission = rel.lexically_relative("state/missions"); !mission.empty() && *mission.begin() != "..")
        directory = root_ / "state/missions" / *mission.begin();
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
            const auto row = json::parse(line);
            item(row);
            if (!directory.empty()) raw_link(directory, row);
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

// Account regular file extents separately from logical lengths. Shared
// extents remain attributed to each file, never counted as free space.
void Bundle::capacity(json::Value& report, const json::Value& earlier, double interval) const {
    using json::Value;
    auto stores = Value::object();
    auto volumes = Value::object();
    for (const auto& entry : fs::directory_iterator(root_)) {
        struct stat info{};
        struct statvfs stats{};
        if (::lstat(entry.path().c_str(), &info) || !S_ISDIR(info.st_mode) || ::statvfs(entry.path().c_str(), &stats))
            throw std::runtime_error("capacity measurement failed");
        const auto volume = sha256_hex(std::to_string(info.st_dev) + ":" + std::to_string(stats.f_fsid));
        const auto name = entry.path().filename().string();
        const Store s = stores_.contains(name) ? stores_.at(name) : Store{};
        auto value = ai::fields(
            {{"volume", volume}, {"logical_bytes", s.logical}, {"allocated_bytes", s.allocated}, {"files", s.files}});
        if (const auto* past = earlier.find("store_usage"); past && past->is_object() && interval > 0) {
            const auto* prior = past->find(name);
            if (prior && prior->str("volume") == volume && prior->integer("logical_bytes", -1) >= 0 &&
                prior->integer("allocated_bytes", -1) >= 0) {
                value.set("logical_bytes_per_second", (s.logical - prior->integer("logical_bytes")) / interval);
                value.set("allocated_bytes_per_second", (s.allocated - prior->integer("allocated_bytes")) / interval);
            }
        }
        stores.set(name, value);
        if (!volumes.has(volume))
            volumes.set(volume, ai::fields({{"available_bytes", stats.f_bavail * stats.f_frsize},
                                            {"available_inodes", stats.f_files == 0 ? Value() : Value(stats.f_favail)},
                                            {"stores", Value::array()},
                                            {"estimated_seconds_to_full", Value()}}));
        volumes.find(volume)->find("stores")->push(name);
    }
    // Aggregate growth of colocated stores once. Never give each store the
    // entire volume's capacity independently, or extrapolate after a move.
    for (auto& [volume, sample] : volumes.members()) {
        const auto* prior = earlier.find("volumes");
        if (!prior || !prior->is_object() || !prior->has(volume) || interval <= 0) continue;
        const auto* members = prior->find(volume)->find("stores");
        if (!members || !members->is_array() || members->size() != sample.find("stores")->size()) continue;
        double growth = 0;
        bool measured = true;
        for (const auto& store : sample.find("stores")->as_array()) {
            const auto* rate = stores.find(store.as_string())->find("allocated_bytes_per_second");
            if (!rate ||
                std::find(members->as_array().begin(), members->as_array().end(), store) == members->as_array().end()) {
                measured = false;
                break;
            }
            growth += rate->as_number();
        }
        if (!measured) continue;
        sample.set("allocated_bytes_per_second", growth);
        if (growth > 0) sample.set("estimated_seconds_to_full", sample.integer("available_bytes") / growth);
    }
    report.set("store_usage", std::move(stores));
    report.set("volumes", std::move(volumes));
}

void Bundle::report(json::Value& report) const {
    verify_required(*this);
    auto sizes = json::Value::object();
    for (const auto& [name, store] : stores_)
        sizes.set(name, store.logical);
    report.set("store_bytes", sizes);
    report.set("private_objects", objects_.size());
    report.set("original_references", records_);
    report.set("partial_files", transfers_.size());
    report.set("checked_raw_links", checked_raw_);
    // First inventory every entry so a corrupt manifest cannot lead the
    // archive reader through a link or block it on a special file.
    long long archives = 0;
    const auto names = root_ / "authority/bindings.json";
    CredentialBindings bindings;
    try {
        if (fs::exists(names)) bindings = read_credentials(json::parse(research::bounded_file(names, 1048576)));
    } catch (const std::exception&) {
        throw std::runtime_error("invalid names in authority/bindings.json");
    }
    const OfflineBindings scope(std::move(bindings));
    for (const auto& entry : fs::directory_iterator(root_ / "research")) {
        try {
            archives += verify_research(entry.path());
        } catch (const std::exception&) {
            const auto key = sha256_hex(entry.path().stem().string()).substr(0, 12);
            throw std::runtime_error("research verification failed for run digest " + key +
                                     ", check bindings, manifest, request, output and journal");
        }
    }
    for (const auto& [run, _] : returns_)
        if (!fs::is_regular_file(root_ / "research" / (run + ".retired")))
            throw std::runtime_error("missing archived research return");
    report.set("checked_archived_returns", returns_.size());
    report.set("checked_research_archives", archives);
}
}  // namespace ghn::ops
