#include "recovery_witness.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

#include "record_json.hpp"
#include "util.hpp"

namespace ghn::ops {
namespace fs = std::filesystem;

namespace {
using ai::fields;
using json::Value;

void check(bool ok, const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}

bool present(const fs::path& path) {
    return fs::exists(fs::symlink_status(path));
}

bool digest(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string read(const fs::path& path) {
    check(fs::is_regular_file(fs::symlink_status(path)), "expected regular recovery record");
    return read_private_file(path, 8192);
}

// The vault and each store are locked. Use a reserved, private staging
// name so an interruption before rename can be retried without ignoring
// unknown files or deleting another operator's data.
fs::path pending(const fs::path& path) {
    return path.string() + ".pending";
}

enum class Publication { replace, once, revoke };

void put(const fs::path& path, const std::string& data, Publication policy = Publication::replace) {
    const auto temp = policy == Publication::revoke ? path.parent_path() / "revoking" : pending(path);
    Descriptor file;
    if (present(temp)) {
        file = open_private_file(temp, O_WRONLY | O_NONBLOCK, 8192);
        check(!::ftruncate(file.get(), 0), "cannot restart recovery record");
    } else {
        file.reset(::open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600));
        check(bool(file), "cannot stage recovery record");
    }
    write_and_sync(file.get(), data);
    check(read(temp) == data, "recovery record readback failed");
    const int error = policy == Publication::once
                          ? ::renameat2(AT_FDCWD, temp.c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE)
                          : ::rename(temp.c_str(), path.c_str());
    check(!error, "cannot publish recovery record");
    sync_directory(path.parent_path());
}

std::string nonce() {
    unsigned char data[32];
    check(::getrandom(data, sizeof data, 0) == sizeof data, "cannot identify recovery point");
    return hex(data, sizeof data);
}

std::string identity(const fs::path& dir) {
    struct stat info{};
    check(!::lstat(dir.c_str(), &info) && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid() && !(info.st_mode & 077),
          "restore directory missing or replaced");
    return std::to_string(info.st_dev) + ":" + std::to_string(info.st_ino);
}

// The independently kept directory must remain the same one on a new
// host. A private copy of its files is not another grant to activate.
std::string location(const fs::path& dir) {
    struct stat info{};
    check(!::lstat(dir.c_str(), &info) && S_ISDIR(info.st_mode), "missing witness directory");
    return sha256_hex(dir.string() + ":" + std::to_string(info.st_ino));
}

std::string vote(const std::string& id, const Value& decision) {
    return sha256_hex(id + ":" + ai::sorted_json(decision));
}

std::string encoded(const Value& point, bool sealed, const Value& decision, bool confirmed) {
    auto record = fields({{"schema", "ghimera.witness-state/1"},
                          {"point", point},
                          {"sealed", sealed},
                          {"decision", decision},
                          {"confirmed", confirmed}});
    record.set("sha256", ai::content_digest_of(record));
    return ai::sorted_json(record);
}
}  // namespace

RecoveryWitness::RecoveryWitness(const Path& directory, const std::string& expected) {
    directory_ = fs::absolute(directory).lexically_normal();
    refuse_symlinks(directory_);
    check_private_directory(directory_);
    lock_.reset(::open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    check(lock_ && !::flock(lock_.get(), LOCK_EX | LOCK_NB), "recovery witness unavailable or in use");
    const auto path = directory_ / "current.json";
    if (present(path)) {
        wire_ = read(path);
        const auto state = json::parse(wire_);
        for (auto key : {"point", "decision", "sealed", "confirmed"})
            check(state.has(key), "incomplete recovery witness");
        point_ = *state.find("point");
        decision_ = *state.find("decision");
        sealed_ = state.find("sealed")->as_bool();
        confirmed_ = state.find("confirmed")->as_bool();
        check(wire_ == encoded(point_, sealed_, decision_, confirmed_) &&
                  point_.str("schema") == "ghimera.recovery-witness/1" && digest(point_.str("nonce")) &&
                  digest(point_.str("snapshot")) && digest(point_.str("source")) &&
                  point_.str("location") == location(directory_) &&
                  (decision_.is_null() || decision_.str("action") == "revoke" ||
                   (sealed_ && decision_.str("action") == "restore")) &&
                  (!confirmed_ || decision_.str("action") == "restore"),
              "invalid recovery witness");
        id_ = ai::content_digest_of(point_);
    }
    check_location();
    check(expected.empty() || (digest(expected) && id_ == expected), "missing or stale recovery witness");
}

void RecoveryWitness::check_location() const {
    check(fs::equivalent("/proc/self/fd/" + std::to_string(lock_.get()), directory_), "witness directory replaced");
    for (const auto& file : fs::directory_iterator(directory_)) {
        const auto name = file.path().filename();
        if (name == "revoking") {
            check(!claimed() || decision_.str("action") == "revoke", "conflicting pending revocation");
            read(file.path());
        } else if (name == "current.json.pending") {
            read(file.path());
        } else if (name == "decision.sha256.pending") {
            check(claimed() && !present(directory_ / "decision.sha256") &&
                      vote(id_, decision_).starts_with(read(file.path())),
                  "unexpected pending decision");
        } else if (name == "decision.sha256") {
            check(claimed() && read(file.path()) == vote(id_, decision_), "conflicting recovery decision");
        } else
            check(file.path().filename() == "current.json", "unexpected witness entry");
    }
    check(!confirmed_ || present(directory_ / "decision.sha256"), "missing recovery decision");
    const auto path = directory_ / "current.json";
    check(wire_.empty() ? !present(path) : read(path) == wire_, "recovery witness changed");
}

void RecoveryWitness::separate(const Path& root) const {
    check(root != directory_ && !root.string().starts_with(directory_.string() + "/") &&
              !directory_.string().starts_with(root.string() + "/"),
          "keep the witness separate from all installations");
}

void RecoveryWitness::save() {
    check_location();
    auto wire = encoded(point_, sealed_, decision_, confirmed_);
    put(directory_ / "current.json", wire,
        decision_.str("action") == "revoke" ? Publication::revoke : Publication::replace);
    wire_ = std::move(wire);
    check_location();
}

void RecoveryWitness::source(const Path& root) {
    separate(root);
    check(point_.is_null() || point_.str("source") == sha256_hex(root.string()),
          "wrong installation for recovery witness");
    root_ = root;
    for (auto store : {"state", "research", "runs", "delivery", "corpus"}) {
        if (!present(root / store)) continue;
        markers_.push_back(root / store / recovery_fence);
        marker(markers_.back());
    }
}

bool RecoveryWitness::marker(const Path& path) const {
    if (path.filename() == pending(recovery_fence)) {
        const auto final = path.parent_path() / recovery_fence;
        if (std::ranges::find(markers_, final) == markers_.end()) return false;
        check(!id_.empty() && !sealed_ && !present(final) && id_.starts_with(read(path)), "invalid pending fence");
        return true;
    }
    if (path.filename() != recovery_fence || std::ranges::find(markers_, path) == markers_.end()) return false;
    if (!present(path)) return false;
    check(!id_.empty() && read(path) == id_, "conflicting recovery fence");
    return true;
}

void RecoveryWitness::check_markers() const {
    for (const auto& path : markers_)
        check(marker(path), "missing recovery fence");
}

void RecoveryWitness::issue(Value& report, const std::string& review, const std::function<std::string()>& verify) {
    check(!root_.empty() && !claimed(), "witness already used or revoked");
    const auto source_id = sha256_hex(root_.string());
    const auto snapshot = report.str("sha256");
    check(point_.is_null() || point_.str("snapshot") == snapshot, "source changed during fencing");
    const auto plan = fields({{"schema", "ghimera.fence-review/1"},
                              {"source", source_id},
                              {"snapshot", snapshot},
                              {"witness", location(directory_)},
                              {"checks", json::Array{"independent_current_witness", "all_writers_stopped",
                                                     "authority_and_recipient_outcomes_current"}}});
    const auto token = ai::content_digest_of(plan);
    report.set("review", plan);
    report.set("review_digest", token);
    if (sealed_) check_markers();
    if (!review.empty()) {
        check(token == review, "fence review changed");
        if (point_.is_null()) {
            point_ = fields({{"schema", "ghimera.recovery-witness/1"},
                             {"snapshot", snapshot},
                             {"source", source_id},
                             {"nonce", nonce()},
                             {"location", location(directory_)},
                             {"review", token},
                             {"issued_unix", static_cast<long long>(now_seconds())}});
            id_ = ai::content_digest_of(point_);
            save();
        }
        check(point_.str("review") == token, "different witness enrollment");
        for (const auto& path : markers_) {
            if (!marker(path))
                put(path, id_);
            else
                sync_directory(path.parent_path());
        }
        check_markers();
        if (!sealed_) {
            check(verify() == snapshot, "source changed before sealing");
            sealed_ = true;
            save();
        } else
            sync_directory(directory_);
        report.set("applied", true);
    }
    report.set("witness", status());
}

Value RecoveryWitness::status() const {
    const auto phase = present(directory_ / "revoking")      ? "revoking"
                       : point_.is_null()                    ? "empty"
                       : confirmed_                          ? "consumed"
                       : decision_.str("action") == "revoke" ? "revoked"
                       : claimed()                           ? "claimed"
                       : sealed_                             ? "sealed"
                                                             : "preparing";
    return fields({{"schema", "ghimera.witness-status/1"},
                   {"state", phase},
                   {"witness_sha256", id_},
                   {"snapshot", point_.str("snapshot")},
                   {"destination", decision_.str("target")}});
}

void RecoveryWitness::decide(const Value& decision) {
    check(!confirmed_ && (!claimed() || decision_ == decision), "conflicting recovery decision");
    if (!claimed()) {
        decision_ = decision;
        save();
    }
    // Retain an independent no-replace vote. Replacing a single current
    // record with its pre-transfer contents must never reopen the point.
    check_location();
    const auto record = directory_ / "decision.sha256";
    if (!present(record)) put(record, vote(id_, decision_), Publication::once);
    check(read(record) == vote(id_, decision_), "decision readback failed");
    sync_directory(directory_);
}

Value RecoveryWitness::revoke(bool apply) {
    check(!id_.empty() && (!claimed() || decision_.str("action") == "revoke"), "recovery already claimed");
    if (apply) {
        // A power loss may leave one store held, but can never free a writer
        // while the independent record can still authorize a restoration.
        decide(fields({{"action", "revoke"}}));
        for (const auto& path : markers_) {
            const auto temp = pending(path);
            if (present(temp) && marker(temp)) check(!::unlink(temp.c_str()), "cannot release pending store");
            if (marker(path)) check(!::unlink(path.c_str()), "cannot release store");
            sync_directory(path.parent_path());
        }
    }
    auto result = status();
    result.set("applied", apply);
    return result;
}

bool RecoveryWitness::matches(const std::string& snapshot) const {
    check(!present(directory_ / "revoking") && sealed_ && !confirmed_ &&
              (!claimed() || decision_.str("action") == "restore"),
          "witness unavailable for recovery");
    return point_.str("snapshot") == snapshot;
}

// A new claim is recorded after the staged copy passes the full audit and
// before rename. A retry can finish only that inode at that exact destination.
RecoveryWitness::Path RecoveryWitness::resume(const Path& target, const std::string& token) const {
    check_location();
    if (!claimed()) return {};
    const auto name = decision_.str("stage");
    check(!confirmed_ && decision_.str("action") == "restore" &&
              decision_.str("target") == sha256_hex(target.string()) && decision_.str("review") == token &&
              name.starts_with(".ghimera-snapshot-") && name.find('/') == std::string::npos &&
              name.find('\0') == std::string::npos,
          "conflicting restoration claim");
    auto path = target.parent_path() / name;
    check(present(path) != present(target), "missing or conflicting recovery directory");
    if (present(target)) path = target;
    check(identity(path) == decision_.str("inode"), "replacement of claimed recovery directory");
    return path;
}

void RecoveryWitness::publish(const Path& stage, const Path& target, const std::string& token) {
    separate(target);
    if (!claimed()) {
        check(!present(target) && stage.parent_path() == target.parent_path(), "unexpected restore destination");
        sync_directory(target.parent_path());
        decide(fields({{"action", "restore"},
                       {"review", token},
                       {"target", sha256_hex(target.string())},
                       {"stage", stage.filename().string()},
                       {"inode", identity(stage)}}));
    } else
        decide(decision_);
    const auto from = resume(target, token);
    check(from == stage, "restore staging identity changed");
    if (from != target)
        check(!::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, target.c_str(), RENAME_NOREPLACE),
              "cannot publish restored installation");
    sync_directory(target.parent_path());
    check(resume(target, token) == target, "lost restoration identity");
    confirmed_ = true;
    save();
}

}  // namespace ghn::ops
