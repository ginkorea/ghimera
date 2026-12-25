#include "maintenance.hpp"

#include <sqlite3.h>
#include <sys/stat.h>
#include <filesystem>
#include <memory>
#include <set>

#include "collector_lease.hpp"
#include "operations.hpp"
#include "record_json.hpp"
#include "util.hpp"

namespace ghn::ops {
namespace fs = std::filesystem;
namespace {
using json::Value;
using ai::fields;

void require(bool ok, const char* why) {
    if (!ok) throw std::runtime_error(why);
}

void check_db(const fs::path& root, Value& report) {
    const auto path = root / "watch-state.sqlite3";
    sqlite3* ptr = nullptr;
    const auto status = sqlite3_open_v2(path.c_str(), &ptr, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOFOLLOW, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(ptr, sqlite3_close);
    require(status == SQLITE_OK, "cannot open collector database");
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
    empty("SELECT 1 FROM native_outbox WHERE item_offset < 0 OR item_offset > coalesce(item_total,json_array_length(items)) "
          "OR attempt_count<0 LIMIT 1", "invalid delivery cursor");
    long long packed = 0;
    query("SELECT value FROM native_control WHERE kind GLOB 'runs:*' AND json_type(value,'$.receipt_gzip') IS NOT NULL",
          [&](const auto& row) { auto run = json::parse(row); restore(run); ++packed; });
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

// Hash a deterministic, length-delimited inventory. Never interpret paths from
// an untrusted manifest. Digest verification covers relative names as well as bytes.
struct Inventory {
    long long bytes = 0, files = 0;
    Sha256 hash;
    void visit(const fs::path& dir, const fs::path& dest = {}) {
        std::set<fs::path> entries;
        for (const auto& entry : fs::directory_iterator(dir)) entries.insert(entry.path().filename());
        for (const auto& name : entries) {
            const auto path = dir / name;
            const auto type = fs::symlink_status(path);
            const auto key = name.string();
            require(hash.update(std::to_string(key.size()) + ":" + key), "snapshot digest failure");
            if (fs::is_directory(type)) {
                if (!dest.empty()) require(::mkdir((dest / name).c_str(), 0700) == 0, "cannot create snapshot directory");
                require(hash.update("D"), "snapshot digest failure");
                visit(path, dest.empty() ? dest : dest / name);
                require(hash.update("E"), "snapshot digest failure");
                continue;
            }
            require(fs::is_regular_file(type), "stop all writers and remove sockets, special files and links from the snapshot root");
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            require(fd >= 0, "cannot read snapshot file");
            File file(::fdopen(fd, "rb"), std::fclose);
            if (!file) ::close(fd);
            struct stat st{};
            require(file && !::fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == ::geteuid(), "expected owned regular file");
            const auto digest = sha256_file(file.get(), st.st_size);
            require(hash.update("F" + digest), "snapshot digest failure");
            if (!dest.empty()) {
                seek_file(file.get(), 0);
                require(create_exclusive((dest / name).string(), file.get(), st.st_size), "unexpected snapshot entry");
            }
            bytes += st.st_size;
            ++files;
        }
        if (!dest.empty()) sync_dir(dest);
    }
};

struct Stage {
    fs::path dir;
    ~Stage() { if (!dir.empty()) { std::error_code ec; fs::remove_all(dir, ec); } }
};
}  // namespace

Value maintenance(const std::vector<std::string>& args) {
    const auto action = args.empty() ? "" : args[0];
    const bool backup = action == "backup", restoring = action == "restore", verify = action == "verify";
    const bool transfer = backup || restoring;
    const bool compare = action == "audit" && args.size() == 3;
    const size_t count = 2 + compare + transfer + (verify || restoring);
    const bool apply = transfer && args.size() == count + 1 && args.back() == "--apply";
    require((action == "audit" || transfer || verify) && (apply || args.size() == count),
            "use maintenance audit STATE [PREVIOUS_REPORT] | backup STATE DEST [--apply] | verify SNAPSHOT DIGEST | restore SNAPSHOT DEST DIGEST [--apply]");
    State::prepare_directory(args[1], false);
    const auto root = fs::canonical(args[1]);
    CollectorLease lease;
    auto report = fields({{"schema", "ghimera.maintenance/1"}, {"operation", action}, {"applied", false}});
    if (!verify && !restoring) {
        lease.acquire(root.string(), false);
        check_db(root, report);
    }
    fs::path target;
    Stage stage;
    if (transfer) {
        const auto path = fs::absolute(args[2]);
        require(!path.filename().empty() && path.filename() != "." && path.filename() != "..", "name a new target directory");
        target = fs::canonical(path.parent_path()) / path.filename();
        require(!fs::exists(fs::symlink_status(target)) && !target.string().starts_with(root.string() + "/"),
                "target must be new and outside the source");
        if (apply) {
            auto name = (target.parent_path() / ".ghimera-snapshot-XXXXXX").string();
            require(::mkdtemp(name.data()) != nullptr, "cannot create private staging directory");
            stage.dir = name;
        }
    }
    Inventory inventory;
    inventory.visit(root, stage.dir);
    const auto digest = inventory.hash.finish();
    if (restoring || verify) require(digest == args[count - 1], "snapshot digest mismatch");
    report.set("sha256", digest);
    report.set("files", inventory.files);
    report.set("bytes", inventory.bytes);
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
        }
    }
    if (apply) {
        Inventory copy;
        copy.visit(stage.dir);
        require(copy.hash.finish() == digest, "snapshot copy mismatch");
        if (restoring) check_db(stage.dir, report);
        else {
            Inventory after;
            after.visit(root);
            require(after.hash.finish() == digest, "source changed during snapshot");
        }
        require(!::renameat2(AT_FDCWD, stage.dir.c_str(), AT_FDCWD, target.c_str(), RENAME_NOREPLACE), "cannot publish snapshot");
        stage.dir.clear();
        sync_dir(target.parent_path());
        report.set("applied", true);
    }
    return report;
}
}  // namespace ghn::ops
