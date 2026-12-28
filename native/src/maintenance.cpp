#include "maintenance.hpp"

#include <sqlite3.h>
#include <zlib.h>
#include <array>
#include <algorithm>
#include <sys/stat.h>
#include <filesystem>
#include <memory>
#include <set>

#include "collector_lease.hpp"
#include "outbox_codec.hpp"
#include "compaction.hpp"
#include "delegated_jobs.hpp"
#include "operations.hpp"
#include "private_store.hpp"
#include "publication_queue.hpp"
#include "publication_catalog.hpp"
#include "publication_io.hpp"
#include "recovery_archive.hpp"
#include "recovery_bundle.hpp"
#include "recovery_witness.hpp"
#include "record_json.hpp"
#include "repack.hpp"
#include "run_reports.hpp"
#include "retained.hpp"
#include "util.hpp"

namespace ghn::ops {
namespace fs = std::filesystem;
namespace {
using json::Value;
using ai::fields;

void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

// Follow only relative components beneath the locked state root. A receipt
// can reference a separate store, which must be audited by its own operator.
void verify_batch(const fs::path& root, const fs::path& folder, const Value& item) {
    const fs::path key(item.str("key"));
    require(!key.empty() && key.is_relative() && key.string().find('\0') == std::string::npos, "invalid evidence key");
    const auto path = folder / (folder.filename() == "out" ? publication::stored_batch(root / folder, key) : key);
    for (const auto& part : path)
        require(part != ".." && !part.empty(), "invalid evidence key");
    int fd = ::open(root.c_str(), O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
    require(fd >= 0, "cannot access state");
    for (const auto& part : path) {
        const auto next = ::openat(fd, part.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        ::close(fd);
        require(next >= 0, "missing evidence batch");
        fd = next;
    }
    File file(::fdopen(fd, "rb"), std::fclose);
    if (!file) ::close(fd);
    struct stat st{};
    require(file && !::fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == ::geteuid() &&
            st.st_size == item.integer("bytes", -1) && sha256_file(file.get(), st.st_size) == item.str("sha256"),
            "evidence batch disagrees with its receipt");
}

void check_db(const fs::path& root, Value& report, Bundle* bundle = nullptr) {
    const auto path = root / "watch-state.sqlite3";
    sqlite3* ptr = nullptr;
    const auto status = sqlite3_open_v2(path.c_str(), &ptr, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(ptr, sqlite3_close);
    require(status == SQLITE_OK, "cannot open collector database");
    outbox::install(ptr);
    auto query = [&](const char* sql, auto visit) {
        sqlite3_stmt* raw = nullptr;
        require(sqlite3_prepare_v2(ptr, sql, -1, &raw, nullptr) == SQLITE_OK, "unexpected collector schema");
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
        int code;
        while ((code = sqlite3_step(raw)) == SQLITE_ROW) {
            const auto* column = sqlite3_column_text(raw, 0);
            require(column != nullptr, "missing database field");
            visit(std::string(reinterpret_cast<const char*>(column), sqlite3_column_bytes(raw, 0)));
        }
        require(code == SQLITE_DONE, "database busy or damaged");
    };
    query("PRAGMA integrity_check", [](auto text) { require(text == "ok", "sqlite integrity check failed"); });
    auto empty = [&](const char* sql, const char* error) { query(sql, [&](auto) { require(false, error); }); };
    empty("PRAGMA foreign_key_check", "orphaned database relationship");
    Sql checkpoints(ptr, "SELECT id,value FROM native_control WHERE kind=?");
    checkpoints.text(acquisition_kind);
    long long acquired = 0;
    while (checkpoints.step()) {
        const auto id = checkpoints.bytes(0);
        Sql collection(ptr, "SELECT value FROM native_control WHERE kind='collections' AND id=?");
        collection.text(id.substr(0, id.rfind('-')));
        require(collection.step(), "missing acquisition owner");
        const auto owner = json::parse(collection.bytes(0));
        require(id == owner.str("id") + "-" + owner.str("active_run"), "orphan acquisition checkpoint");
        const auto receipt = read_acquisition(checkpoints.bytes(1), id);
        require(receipt.str("record_source") == owner.str("record_source") &&
                receipt.str("spec_sha256") == owner.str("spec_sha256"), "acquisition checkpoint scope changed");
        ++acquired;
    }
    report.set("acquisition_checkpoints", acquired);
    empty("SELECT 1 FROM native_control c LEFT JOIN native_control r ON r.kind='runs:'||c.id "
          "AND r.id=json_extract(c.value,'$.active_run') WHERE c.kind='collections' "
          "AND json_extract(c.value,'$.active_run') IS NOT NULL AND r.id IS NULL LIMIT 1", "missing active run");
    empty("SELECT 1 FROM native_control p LEFT JOIN native_control e ON e.kind='trigger-events' AND e.id=p.id "
          "WHERE p.kind='trigger-pending' AND (e.id IS NULL OR json_extract(e.value,'$.state') IS NOT 'pending') LIMIT 1",
          "orphaned trigger reservation");
    empty("SELECT 1 FROM native_control e LEFT JOIN native_control j ON j.kind='trigger-job' "
          "AND j.id=json_extract(e.value,'$.job_id') WHERE e.kind='trigger-events' "
          "AND json_extract(e.value,'$.state')='launched' AND j.value IS NOT e.id LIMIT 1", "missing trigger admission");
    empty("SELECT 1 FROM native_control c LEFT JOIN native_control s ON s.kind='catalog-snapshots' AND s.id=c.value "
          "WHERE c.kind='catalog' AND c.id='active' AND s.id IS NULL", "missing active catalog");
    // A delegated collection has one scheduler entry or one archived entry.
    empty(R"SQL(
        SELECT 1 FROM native_control q
        LEFT JOIN native_control a ON a.kind='delegation-archived' AND a.id=json_extract(q.value,'$.collection_id')
        LEFT JOIN native_control c ON c.kind='collections' AND c.id=json_extract(q.value,'$.collection_id')
        WHERE q.kind='delegation-requests' AND (a.id IS NULL) = (c.id IS NULL) LIMIT 1
    )SQL", "missing or conflicting private mission");
    long long retired = 0;
    query(R"SQL(
        SELECT json_object('id',a.id, 'mission',json(a.value), 'request',json(q.value),
                           'status',json(s.value), 'first',json(r.value), 'pending',p.id, 'inflight',d.id)
        FROM native_control a
        LEFT JOIN native_control q ON q.kind='delegation-requests' AND q.id=json_extract(a.value,'$.delegation')
        LEFT JOIN native_control s ON s.kind='delegation-status' AND s.id=q.id
        LEFT JOIN native_control r ON r.kind='runs:'||a.id AND r.id='0000000000000001'
        LEFT JOIN native_control p ON p.kind='delegation-pending' AND p.id=q.id
        LEFT JOIN native_control d ON d.kind='provider-inflight' AND d.id='mission-'||a.id
        WHERE a.kind='delegation-archived'
    )SQL", [&](const std::string& row) {
        const auto saved = json::parse(row);
        require(saved.find("pending")->is_null() && saved.find("inflight")->is_null(),
                "unsettled archived delegation");
        const auto& mission = *saved.find("mission");
        require(mission.str("id") == saved.str("id") && mission.has("retired") &&
                mission.find("retired")->as_bool(), "invalid archived mission");
        const auto& status = *saved.find("status");
        delegation::verify_retirement(*saved.find("request"), mission, status, *saved.find("first"));
        if (bundle && status.has("return")) bundle->expect_return(mission.str("delegation"), *status.find("return"));
        ++retired;
    });
    report.set("archived_delegations", retired);
    empty("SELECT 1 FROM native_outbox WHERE item_offset < 0 OR attempt_count < 0 OR "
          "item_offset > coalesce(item_total,json_array_length(ghimera_rows(items))) LIMIT 1", "invalid delivery cursor");
    empty("SELECT 1 FROM native_outbox WHERE item_offset+attempt_count > json_array_length(ghimera_rows(items)) "
          "OR item_total <> json_array_length(ghimera_rows(items)) LIMIT 1", "invalid delivery reservation");
    query("SELECT count(*) FROM native_outbox WHERE typeof(items)='blob'",
          [&](const auto& count) { report.set("compressed_outbox_entries", std::stoll(count)); });
    if (bundle) {
        // Read shared originals once, with the same fallback to inline bodies used by delivery.
        Sql bodies(ptr, "SELECT sha,body FROM native_outbox_raw WHERE length(body)>0 "
                        "UNION ALL SELECT o.raw_sha,o.raw_body FROM native_outbox o "
                        "LEFT JOIN native_outbox_raw r ON r.sha=o.raw_sha "
                        "WHERE o.raw_sha<>'' AND coalesce(length(r.body),0)=0");
        long long checked = 0;
        while (bodies.step()) {
            require(sha256_hex(bodies.bytes(1)) == bodies.bytes(0), "pending original digest mismatch");
            ++checked;
        }
        report.set("checked_pending_originals", checked);
    }
    State snapshot(root, false, true);
    publication::Catalog catalog(snapshot);
    long long packed = 0, verified = 0, external = 0, archived = 0;
    const auto check_batch = [&](const Value& batch) {
        const auto store = batch.str("store");
        auto folder = starts_with(store, "dir:/") ?
            fs::path(store.substr(4)).lexically_relative(root) : fs::path{};
        if (bundle && starts_with(store, "dir:/")) {
            folder = bundle->destination(store.substr(4));
        }
        if (folder.empty() || (!bundle && *folder.begin() == "..")) {
            ++external;
            return;
        }
        if (const auto* keys = batch.find("keys"))
            for (const auto& item : keys->as_array()) {
                const auto& base = bundle ? root.parent_path() : root;
                if (folder.filename() == "out" && publication::relative_key(item.str("key")) && !fs::exists(fs::symlink_status(base / folder / item.str("key"))) &&
                    catalog.retired_receipt(batch.str("publication_id"), item)) {
                    ++archived;
                    continue;
                }
                verify_batch(base, folder, item);
                ++verified;
            }
    };
    query("SELECT value FROM native_control WHERE kind GLOB 'standing-delivery-receipts:*'",
          [&](const auto& row) { check_batch(json::parse(row)); });
    query("SELECT value FROM native_control WHERE kind GLOB 'runs:*'", [&](const auto& row) {
        auto run = json::parse(row);
        if (run.has("receipt_gzip")) {
            restore(run);
            ++packed;
        }
        const auto* receipt = run.find("receipt");
        const auto* feed = receipt ? receipt->find("feed") : nullptr;
        const auto* batches = feed ? feed->find("batches") : nullptr;
        if (!batches || !batches->is_array()) return;
        for (const auto& batch : batches->as_array()) check_batch(batch);
    });
    report.set("checked_batches", verified);
    if (archived) report.set("archived_batches", archived);
    report.set("external_batches", external);
    query("SELECT json_array(id,json(value)) FROM native_control WHERE kind='catalog-snapshots'", [](const auto& row) {
        const auto pair = json::parse(row);
        const auto& saved = pair.as_array().at(1);
        require(pair.as_array().front().as_string() == (saved.is_null() ? "empty" : ai::content_digest_of(saved)),
                "catalog revision mismatch");
    });
    for (auto [name, sql] : {std::pair{"pending_deliveries", "SELECT count(*) FROM native_outbox"},
                              {"pending_events", "SELECT count(*) FROM native_control WHERE kind='trigger-pending'"},
                              {"checkpoints", "SELECT count(*) FROM native_control WHERE kind LIKE '%-acquisition-checkpoint'"}})
        query(sql, [&](auto n) { report.set(name, std::stoll(n)); });
    if (bundle) {
        query("SELECT json_array(id,json(value)) FROM native_control WHERE kind='artifact-download'", [&](const auto& row) {
            const auto pair = json::parse(row);
            bundle->partial(pair.as_array()[0].as_string(), pair.as_array()[1]);
        });
        report.set("partial_transfers", bundle->active_transfers());
        query("SELECT json_extract(value,'$.item') FROM native_control WHERE kind GLOB 'delegation-items:*'", [&](const auto& row) {
            bundle->item(json::parse(row));
        });
        query("SELECT j.value FROM native_outbox o, json_each(ghimera_rows(o.items)) j", [&](const auto& row) {
            bundle->item(json::parse(row));
        });
    }
    publication::Ledger(snapshot).audit(root, bundle != nullptr, report);
    report.set("checked_receipts", packed);
    report.set("database", "ok");
}

void sync_dir(const fs::path& dir) {
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    require(fd >= 0, "cannot open snapshot directory");
    const bool synced = !::fsync(fd);
    ::close(fd);
    require(synced, "cannot sync snapshot directory");
}

void verify_original(int fd, const std::string& digest) {
    const int copy = ::dup(fd);
    require(copy >= 0, "cannot open original");
    auto* stream = ::gzdopen(copy, "rb");
    if (!stream) ::close(copy);
    require(stream, "cannot read original");
    std::unique_ptr<gzFile_s, decltype(&gzclose)> input(stream, gzclose);
    require(!::gzdirect(stream), "invalid compressed original");
    Sha256 hash;
    std::array<char, 65536> buffer;
    int size;
    while ((size = ::gzread(stream, buffer.data(), buffer.size())) > 0)
        require(hash.update({buffer.data(), static_cast<size_t>(size)}), "original digest failure");
    require(!size && ::gzclose(input.release()) == Z_OK && hash.finish() == digest, "original digest mismatch");
}

// Hash length-delimited names and bytes, including directory boundaries.
struct Inventory {
    Bundle* bundle = nullptr;
    Repack* repack = nullptr;
    ArchiveWriter* archive = nullptr;
    const RecoveryWitness* fence = nullptr;
    bool originals = false;
    long long checked = 0;
    long long bytes = 0, files = 0, allocated = 0;
    long long staging_files = 0, staging_bytes = 0;
    long long framing = 64;
    Sha256 hash;
    void visit(const fs::path& dir, const fs::path& dest = {}) {
        std::set<fs::path> entries;
        for (const auto& entry : fs::directory_iterator(dir)) entries.insert(entry.path().filename());
        for (const auto& name : entries) {
            const auto path = dir / name;
            if (fence && fence->marker(path)) continue;
            const auto type = fs::symlink_status(path);
            const auto key = name.string();
            framing += key.size() + 24;
            require(hash.update(std::to_string(key.size()) + ":" + key), "snapshot digest failure");
            if (fs::is_directory(type)) {
                if (repack && !dest.empty()) State::prepare_directory(dest / name, true, "staged directory");
                else if (!dest.empty()) require(::mkdir((dest / name).c_str(), 0700) == 0, "cannot create snapshot directory");
                require(hash.update("D"), "snapshot digest failure");
                if (archive) archive->enter(key);
                visit(path, dest.empty() ? dest : dest / name);
                if (archive) archive->leave();
                require(hash.update("E"), "snapshot digest failure");
                continue;
            }
            require(fs::is_regular_file(type), "stop all writers and remove sockets, special files and links from the snapshot root");
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (fd < 0) throw std::runtime_error("cannot read snapshot file");
            File file(::fdopen(fd, "rb"), std::fclose);
            if (!file) ::close(fd);
            struct stat st{};
            require(file && !::fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == ::geteuid(), "expected owned regular file");
            if (originals && key.size() > 64 && key[64] == '.' && key.ends_with(".gz") &&
                std::find(path.begin(), path.end(), "raw") != path.end() &&
                key.find_first_not_of("0123456789abcdef") == 64) {
                verify_original(fd, key.substr(0, 64));
                seek_file(file.get(), 0);
                ++checked;
            }
            const auto digest = archive ? archive->file(key, file.get(), st.st_size)
                : !repack && !dest.empty() ? stage_snapshot_file((dest / name).string(), file.get(), st.st_size)
                                            : sha256_file(file.get(), st.st_size);
            allocated += st.st_blocks * 512;
            if (bundle) bundle->file(path, digest, st.st_size, st.st_blocks, fd);
            require(hash.update("F" + digest), "snapshot digest failure");
            if (repack && dest.empty()) repack->measure(path, st.st_size);
            else if (repack) repack->copy(path, dest / name, digest, fd, st.st_size);
            if (key.starts_with(".ghimera-object-") || key.starts_with(".pending-")) {
                ++staging_files;
                staging_bytes += st.st_size;
            }
            bytes += st.st_size;
            ++files;
        }
        if (repack && !dest.empty())
            require(std::distance(fs::directory_iterator(dest), fs::directory_iterator()) == static_cast<long>(entries.size()),
                    "unexpected staged files");
        if (!dest.empty()) sync_dir(dest);
    }
};

struct Stage {
    fs::path dir;
    ~Stage() { if (!dir.empty()) { std::error_code ec; fs::remove_all(dir, ec); } }
};
}  // namespace

Value maintenance(const std::vector<std::string>& command) {
    const bool bundled = !command.empty() && command.front() == "bundle";
    const std::vector<std::string> args(command.begin() + bundled, command.end());
    const auto action = args.empty() ? "" : args[0];
    if (bundled && action == "witness-status") {
        require(args.size() == 2, "use maintenance bundle witness-status VAULT");
        return RecoveryWitness(args[1]).status();
    }
    if (bundled && action == "revoke") {
        require((args.size() == 3 || (args.size() == 4 && args.back() == "--apply")) && !args[2].empty(),
                "use maintenance bundle revoke VAULT WITNESS_SHA256 [--apply]");
        return RecoveryWitness(args[1], args[2]).revoke(args.size() == 4);
    }
    const bool fencing = bundled && action == "fence", releasing = bundled && action == "release";
    const bool archiving = bundled && action == "archive";
    const bool backup = action == "backup" || archiving, restoring = action == "restore", verify = action == "verify";
    const bool reclaim = bundled && action == "reclaim";
    const bool compact = action == "compact";
    const bool readers = action == "reader-rollback";
    const bool unpack = action == "unpack-outbox";
    const bool repacking = bundled && action == "repack";
    const bool transfer = backup || restoring || repacking;
    const bool compare = action == "audit" && args.size() == 3;
    size_t count = 2;
    if (compare || backup || verify || fencing) count = 3;
    if (restoring || repacking || releasing) count = 4;
    if (compact) count = 5;
    const bool packed = bundled && (verify || restoring) && args.size() >= count + 2 && args[count] == "--archive";
    const size_t proof_at = count + (packed ? 2 : 0);
    const bool current = restoring && args.size() >= proof_at + 2 && args[proof_at] == "--current";
    const bool detached = bundled && restoring && args.size() >= proof_at + 3 && args[proof_at] == "--witness";
    const size_t options = proof_at + (current ? 2 : detached ? 3 : 0);
    bool apply = false;
    if (args.size() > options && args.back() == "--apply") {
        if (restoring)
            apply = args.size() == options + 3 && args[options] == "--reconciled";
        else if (backup || releasing)
            apply = args.size() == options + 1;
        else if (fencing || compact || repacking || reclaim || readers || unpack)
            apply = args.size() == options + 2 && !args[options].empty();
    }
    const bool supported = fencing || releasing || action == "audit" || transfer || verify || reclaim || compact || readers || unpack;
    require(supported && (apply || args.size() == options),
            "use maintenance audit STATE [PREVIOUS_REPORT] | reader-rollback STATE [REVIEW --apply] | unpack-outbox STATE [REVIEW --apply] | "
            "compact STATE reuse|incremental|full MIN_BYTES WRITE_ESTIMATE_LIMIT [REVIEW --apply] | "
            "backup STATE DEST [--apply] | bundle archive ROOT DEST [--apply] | "
            "verify SNAPSHOT DIGEST [--archive STREAM_SHA256] | restore SNAPSHOT DEST DIGEST [--archive STREAM_SHA256] "
            "[--current STATE | --witness VAULT WITNESS_SHA256] [--reconciled REVIEW --apply] | "
            "bundle fence ROOT VAULT [REVIEW --apply] | bundle release ROOT VAULT WITNESS_SHA256 [--apply]");
    State::prepare_directory(args[1], false);
    const auto root = fs::canonical(args[1]);
    CollectorLease lease;
    Bundle bundle(root);
    Descriptor research, publisher;
    auto acquire = [&](const fs::path& dir) {
        const auto state = bundled ? dir / "state" : dir;
        lease.acquire(state.string(), false, fencing || releasing);
        publisher.reset(::open(state.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY));
        require(publisher && !flock(publisher.get(), LOCK_EX | LOCK_NB), "state unavailable or publisher active");
        if (bundled) {
            research.reset(::open((dir / "research").c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY));
            require(research && !flock(research.get(), LOCK_EX | LOCK_NB), "research store unavailable or active");
        }
    };
    if (bundled) {
        if (!packed) bundle.validate_layout();
        require(!restoring || current || detached, "bundle restore requires --current or --witness and a fenced installation");
    }
    auto report = fields({{"schema", "ghimera.maintenance/1"}, {"operation", action}, {"applied", false}});
    std::optional<RecoveryWitness> witness;
    if (detached) {
        require(!args[proof_at + 2].empty(), "supply the trusted witness digest");
        witness.emplace(args[proof_at + 1], args[proof_at + 2]);
        witness->separate(root);
        require(witness->matches(args[count - 1]), "current state differs, obtain a current snapshot");
    }
    if (!verify && !restoring) {
        acquire(root);
        if (fencing || releasing) {
            require(!releasing || !args[3].empty(), "supply the trusted witness digest");
            witness.emplace(args[2], releasing ? args[3] : "");
            witness->source(root);
            if (releasing) return witness->revoke(apply);
        }
        check_db(bundled ? root / "state" : root, report, bundled ? &bundle : nullptr);
    }
    fs::path target, latest, resume;
    if (current) {
        State::prepare_directory(args[proof_at + 1], false);
        latest = fs::canonical(args[proof_at + 1]);
        require(latest != root && !latest.string().starts_with(root.string() + "/") &&
                !root.string().starts_with(latest.string() + "/"), "use a separate quiescent state root");
        acquire(latest);
    }
    Stage stage;
    if (transfer) {
        const auto path = fs::absolute(args[2]);
        require(!path.filename().empty() && path.filename() != "." && path.filename() != "..", "name a new target directory");
        target = fs::canonical(path.parent_path()) / path.filename();
        require(((repacking && apply) || (detached && witness->claimed()) || !fs::exists(fs::symlink_status(target))) && target != root && !target.string().starts_with(root.string() + "/"),
                "target must be new and outside the source");
        if (restoring) {
            require(!current || !target.string().starts_with(latest.string() + "/"), "restore outside the current state");
            // Bind reconciliation to this exact destination, snapshot and optional
            // current-state witness. No approval is inherited from the snapshot.
            auto review = fields({{"schema", "ghimera.restore-review/1"}, {"snapshot", args[count - 1]},
                {"destination", sha256_hex(target.string())}, {"current", current ? sha256_hex(latest.string()) : ""},
                {"checks", json::Array{"authority_and_revocations", "later_admissions", "deliveries_and_unknown_outcomes", "old_writer_fenced"}}});
            if (detached) {
                witness->separate(target);
                review.set("schema", "ghimera.restore-review/2");
                review.set("witness", args[proof_at + 2]);
                report.set("witness", witness->status());
                report.set("current_matches", true);
            }
            if (packed) review.set("archive_sha256", args[count + 1]);
            const auto token = ai::content_digest_of(review);
            if (detached && witness->claimed()) {
                resume = witness->resume(target, token);
                acquire(resume);
            }
            report.set("review", review);
            report.set("review_digest", token);
            if (apply) require(args[options + 1] == token, "restore review changed, preview and reconcile again");
        }
        if (apply && !repacking && resume.empty()) {
            auto name = (target.parent_path() / ".ghimera-snapshot-XXXXXX").string();
            require(::mkdtemp(name.data()) != nullptr, "cannot create private staging directory");
            stage.dir = name;
        }
    }
    std::optional<Repack> repack;
    Inventory inventory;
    if (repacking) inventory.repack = &repack.emplace(root, args[3]);
    if (fencing) inventory.fence = &*witness;
    inventory.originals = bundled || !verify;
    inventory.bundle = bundled ? &bundle : nullptr;
    std::unique_ptr<ArchiveWriter> writer;
    if (archiving && apply) {
        writer = std::make_unique<ArchiveWriter>(stage.dir);
        inventory.archive = writer.get();
    }
    std::string digest;
    auto archive_info = [&](const fs::path& directory, const std::string& expected) {
        const auto proof = read_archive(directory, expected);
        report.set("archive", fields({{"schema", "ghimera.private-archive/1"}, {"sha256", expected},
                                     {"bytes", proof.stored}, {"allocated_bytes", proof.allocated},
                                     {"estimated_restore_bytes", proof.restore_bytes}}));
        return proof;
    };
    if (packed) {
        const auto proof = archive_info(root, args[count + 1]);
        digest = proof.tree_sha256;
        inventory.files = proof.files;
        inventory.bytes = proof.bytes;
        inventory.allocated = proof.allocated;
    } else {
        inventory.visit(root, archiving ? fs::path{} : stage.dir);
        if (bundled) bundle.report(report);
        report.set("checked_originals", inventory.checked);
        digest = inventory.hash.finish();
    }
    if (inventory.staging_files) {
        report.set("staging_files", inventory.staging_files);
        report.set("staging_bytes", inventory.staging_bytes);
    }
    if (restoring || verify) require(digest == args[count - 1], "snapshot digest mismatch");
    if (current) {
        // Be conservative, even a newly written checkpoint can represent a
        // delivery, revocation or observation absent from the snapshot.
        Inventory witness;
        witness.visit(latest);
        const auto matches = witness.hash.finish() == digest;
        report.set("current_matches", matches);
        if (!matches) {
            report.erase("review_digest");
            report.set("refusal", "current_state_diverged");
            require(!apply, "current state differs, preserve it and reconcile later work before restoring");
        }
    }
    report.set("sha256", digest);
    report.set("files", inventory.files);
    report.set("bytes", inventory.bytes);
    report.set("allocated_bytes", inventory.allocated);
    if (archiving) {
        const auto estimate = retained::storage_limit(inventory.bytes + inventory.framing);
        report.set("estimated_workspace_bytes", estimate);
        report.set("destination_available_bytes", static_cast<long long>(fs::space(target.parent_path()).available));
    }
    if (packed) report.set("archive_verification", apply ? "expanded_and_audited" : "stream_and_inventory");
    if (fencing) {
        witness->issue(report, apply ? args[3] : "", [&] {
            Inventory after;
            after.fence = &*witness;
            after.visit(root);
            return after.hash.finish();
        });
        return report;
    }
    if (action == "audit" || backup) {
        const auto now = now_seconds();
        const auto free = static_cast<long long>(fs::space(root).available);
        report.set("sampled_at", now);
        report.set("available_bytes", free);
        report.set("root_id", sha256_hex(root.string()));
        if (compare) {
            const auto old = json::parse(read_file(args[2]));
            require(old.str("schema") == report.str("schema") && old.str("root_id") == report.str("root_id") &&
                    old.has("bytes") && old.has("sampled_at") && old.find("sampled_at")->is_number() &&
                    old.integer("bytes") >= 0, "expected an earlier report for this root");
            const double interval = now - old.find("sampled_at")->as_number();
            require(interval > 0, "report must precede this audit");
            const double rate = (inventory.bytes - old.integer("bytes")) / interval;
            report.set("bytes_per_second", rate);
            report.set("estimated_seconds_to_full", rate > 0 ? Value(free / rate) : Value());
            if (bundled) bundle.capacity(report, old, interval);
        } else if (bundled) bundle.capacity(report);
    }
    if (compact || unpack || readers) {
        const auto state = bundled ? root / "state" : root;
        if (readers) rollback_readers(state, args, report);
        else if (unpack) unpack_outbox(state, args, report);
        else compact_database(state, args, report);
        if (apply) {
            Bundle updated(root);
            auto verified = Value::object();
            check_db(state, verified, bundled ? &updated : nullptr);
            Inventory retained;
            retained.originals = true;
            retained.bundle = bundled ? &updated : nullptr;
            retained.visit(root);
            if (bundled) updated.report(verified);
            report.set("verified", std::move(verified));
            report.set("after_sha256", retained.hash.finish());
        }
        return report;
    }
    if (repack) {
        repack->review(target, digest, report);
        if (!apply) return report;
        require(args[4] == report.str("review_digest"), "conversion review changed, preview again");
        const auto layout = repack->begin();
        if (!repack->published()) {
            Inventory source;
            source.repack = &*repack;
            source.visit(root, layout);
            require(source.hash.finish() == digest, "source changed during conversion");
        }
        Bundle converted(layout);
        converted.validate_layout();
        auto verified = Value::object();
        check_db(layout / "state", verified, &converted);
        Inventory result;
        result.originals = true;
        result.bundle = &converted;
        result.visit(layout);
        converted.report(verified);
        require(result.files == inventory.files && result.checked == inventory.checked &&
                verified.integer("checked_research_archives") == report.integer("checked_research_archives"),
                "converted inventory mismatch");
        report.set("converted_sha256", result.hash.finish());
        report.set("converted_total_bytes", result.bytes);
        report.set("verified", std::move(verified));
        Inventory after;
        after.visit(root);
        require(after.hash.finish() == digest, "source changed during verification");
        repack->publish(report);
        return report;
    }
    if (reclaim) {
        require(!apply || args[2]==digest,"reclamation review changed, preview again");
        bundle.reclaim(report,apply);
        return report;
    }
    if (apply) {
        const auto copy_root = resume.empty() ? stage.dir : resume;
        if (archiving) {
            const auto proof = archive_info(stage.dir, writer->finish());
            require(proof.tree_sha256 == digest && proof.files == inventory.files && proof.bytes == inventory.bytes,
                    "archive copy mismatch");
        } else if (packed) {
            if (resume.empty())
                require(read_archive(root, args[count + 1], stage.dir).tree_sha256 == digest, "archive changed");
            Bundle restored(copy_root);
            restored.validate_layout();
            Inventory copy;
            copy.bundle = &restored;
            copy.originals = true;
            copy.visit(copy_root);
            require(copy.hash.finish() == digest, "expanded snapshot mismatch");
            check_db(copy_root / "state", report, &restored);
            restored.report(report);
            report.set("checked_originals", copy.checked);
        } else {
            Inventory copy;
            copy.visit(copy_root);
            require(copy.hash.finish() == digest, "snapshot copy mismatch");
            if (restoring) {
                if (bundled) {
                    Bundle restored(copy_root);
                    check_db(copy_root / "state", report, &restored);
                    restored.verify_required(bundle);
                } else check_db(stage.dir, report);
            }
        }
        if (!restoring) {
            Inventory after;
            after.visit(root);
            require(after.hash.finish() == digest, "source changed during snapshot");
        }
        if (detached) {
            // Keep a claimed staging directory across uncertain publication.
            stage.dir.clear();
            witness->publish(copy_root, target, report.str("review_digest"));
            report.set("witness", witness->status());
        } else {
            require(!::renameat2(AT_FDCWD, stage.dir.c_str(), AT_FDCWD, target.c_str(), RENAME_NOREPLACE), "cannot publish snapshot");
            stage.dir.clear();
            sync_dir(target.parent_path());
        }
        report.set("applied", true);
    }
    return report;
}
}  // namespace ghn::ops
