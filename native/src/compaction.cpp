#include "compaction.hpp"

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <bit>
#include <charconv>
#include <memory>

#include "private_store.hpp"
#include "outbox_codec.hpp"
#include "record_json.hpp"
#include "reader_layout.hpp"
#include "util.hpp"

namespace ghn::ops {
namespace {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

void need(bool ok, const char* error) {
    if (!ok) throw DatabaseError(error);
}

long long positive(const std::string& value) {
    long long number = 0;
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, number);
    need(result.ec == std::errc{} && result.ptr == end && number > 0, "specify positive byte limits");
    return number;
}

Database open_database(const fs::path& path, bool write) {
    sqlite3* ptr = nullptr;
    const auto mode = write ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    const auto status = sqlite3_open_v2(path.c_str(), &ptr, mode | SQLITE_OPEN_NOFOLLOW, nullptr);
    Database db(ptr, sqlite3_close);
    need(status == SQLITE_OK, "cannot open database for compaction");
    if (write) {
        const auto code = sqlite3_exec(ptr,
                                       "PRAGMA synchronous=FULL;PRAGMA locking_mode=EXCLUSIVE;"
                                       "BEGIN EXCLUSIVE;ROLLBACK",
                                       nullptr, nullptr, nullptr);
        need(code == SQLITE_OK, "database busy, stop readers and writers before compaction");
    }
    return db;
}

long long pragma(sqlite3* db, const char* name) {
    Sql row(db, "PRAGMA " + std::string(name));
    need(row.step() && !row.null(0) && row.number(0) >= 0, "missing database size");
    return row.number(0);
}

struct Geometry {
    long long pages, page_size, free, mode;
    explicit Geometry(sqlite3* db)
        : pages(pragma(db, "page_count")), page_size(pragma(db, "page_size")), free(pragma(db, "freelist_count")),
          mode(pragma(db, "auto_vacuum")) {
        need(pages > 0 && pages <= 0xffffffffLL && page_size >= 512 && page_size <= 65536 && free <= pages,
             "invalid page geometry");
    }
    Value summary() const {
        return fields({{"pages", pages},
                       {"page_bytes", page_size},
                       {"reusable_pages", free},
                       {"reusable_bytes", free * page_size},
                       {"incremental_supported", mode == 2}});
    }
};

struct FileUsage {
    long long allocated = 0, size = 0;
    explicit FileUsage(const fs::path& path) {
        struct stat st{};
        if (::lstat(path.c_str(), &st)) {
            need(errno == ENOENT && path.extension() != ".sqlite3", "cannot inspect database files");
            return;
        }
        need(S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_uid == ::geteuid(),
             "compaction requires an unshared regular database");
        size = st.st_size;
        allocated = st.st_blocks * 512;
    }
};

// Compare the schema and every typed, length-delimited value. SQLite may
// renumber hidden rowids during VACUUM. Only declared columns carry identity.
void rows(sqlite3* db, const std::string& query, Sha256& digest) {
    sqlite3_stmt* raw = nullptr;
    const int status = sqlite3_prepare_v2(db, query.c_str(), -1, &raw, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> held(raw, sqlite3_finalize);
    need(status == SQLITE_OK, "database schema verification failed");
    const int columns = sqlite3_column_count(raw);
    int code;
    while ((code = sqlite3_step(raw)) == SQLITE_ROW) {
        need(digest.update("R"), "row digest failed");
        for (int i = 0; i < columns; ++i) {
            const auto type = sqlite3_column_type(raw, i);
            if (type == SQLITE_NULL)
                need(digest.update("N"), "row digest failed");
            else if (type == SQLITE_INTEGER)
                need(digest.update("I" + std::to_string(sqlite3_column_int64(raw, i)) + ";"), "row digest failed");
            else if (type == SQLITE_FLOAT) {
                const auto bits = std::bit_cast<uint64_t>(sqlite3_column_double(raw, i));
                need(digest.update("F" + std::to_string(bits) + ";"), "row digest failed");
            } else {
                const auto* data = static_cast<const char*>(sqlite3_column_blob(raw, i));
                const auto n = sqlite3_column_bytes(raw, i);
                need((data || (!n && sqlite3_errcode(db) != SQLITE_NOMEM)) &&
                         digest.update((type == SQLITE_BLOB ? "B" : "T") + std::to_string(n) + ":") &&
                         (!n || digest.update({data, static_cast<size_t>(n)})),
                     "row digest failed");
            }
        }
    }
    need(code == SQLITE_DONE, "row verification failed");
}

std::string quote(const std::string& name) {
    need(!name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") ==
                              std::string::npos,
         "unexpected database identifier");
    return "\"" + name + "\"";
}

std::string records(sqlite3* db, bool unpack = false) {
    Sha256 digest;
    rows(db, "SELECT type,name,tbl_name,sql FROM sqlite_schema ORDER BY type,name", digest);
    Sql tables(db, "SELECT name,sql FROM sqlite_schema WHERE type='table' ORDER BY name");
    while (tables.step()) {
        const auto table = tables.bytes(0);
        need(tables.bytes(1).starts_with("CREATE TABLE ") && digest.update("D" + quote(table)),
             "unexpected database schema");
        Sql keys(db, "SELECT name FROM pragma_table_info(?) WHERE pk>0 ORDER BY pk");
        keys.text(table);
        std::string order;
        while (keys.step()) {
            if (!order.empty()) order += ",";
            order += quote(keys.bytes(0));
        }
        std::string columns = "*";
        if (unpack && table == "native_outbox") {
            columns.clear();
            Sql names(db, "SELECT name FROM pragma_table_info('native_outbox') ORDER BY cid");
            while (names.step()) {
                const auto name = names.bytes(0);
                if (!columns.empty()) columns += ",";
                columns += name == "items" ? "ghimera_rows(items)" : quote(name);
            }
        }
        rows(db, "SELECT " + columns + " FROM " + quote(table) + " ORDER BY " + (order.empty() ? "rowid" : order),
             digest);
    }
    return digest.finish();
}
}  // namespace

void rollback_readers(const fs::path& state, const std::vector<std::string>& args, Value& report) {
    const auto path = state / "watch-state.sqlite3";
    const FileUsage file(path);
    auto db = open_database(path, false);
    auto fingerprint = [&](bool current) {
        const auto layout = reader_layout::inspect(db.get());
        need(layout.current == current, "reader layout changed");
        Sha256 digest;
        for (const auto& name : layout.tables) {
            need(!name.empty() && digest.update("table"), "incomplete reader state");
            rows(db.get(), "SELECT rowid,* FROM " + quote(name) + " ORDER BY rowid", digest);
        }
        return digest.finish();
    };
    const auto current = reader_layout::inspect(db.get()).current;
    const auto before = fingerprint(current);
    db.reset();
    auto review = fields({{"schema", "ghimera.reader-rollback/1"},
                          {"source", report.str("sha256")},
                          {"root_id", sha256_hex(state.string())},
                          {"records_sha256", before},
                          {"required", current}});
    const auto token = ai::content_digest_of(review);
    report.set("review", review);
    report.set("review_digest", token);
    if (args.size() != 4) return;
    need(args.at(2) == token, "reader state changed, preview again");
    if (!current) return;

    db = open_database(path, true);
    Sql(db.get(), "BEGIN EXCLUSIVE").run();
    need(fingerprint(true) == before, "reader state changed before rollback");
    reader_layout::rollback(db.get());
    need(fingerprint(false) == before, "reader rollback changed records");
    need(sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK,
         "reader rollback interrupted, audit and preview again");
    db.reset();
    sync_directory(state);
    report.set("applied", true);
    report.set("records_verified", true);
}

void unpack_outbox(const fs::path& state, const std::vector<std::string>& args, Value& report) {
    const auto path = state / "watch-state.sqlite3";
    const FileUsage file(path);
    auto db = open_database(path, false);
    outbox::install(db.get());
    auto logical = records(db.get(), true);
    long long count, before, expanded;
    {
        Sql stats(
            db.get(),
            "SELECT count(*),coalesce(sum(length(items)),0),"
            "coalesce(sum(length(CAST(ghimera_rows(items) AS BLOB))),0) FROM native_outbox WHERE typeof(items)='blob'");
        need(stats.step(), "cannot inspect compressed queue");
        count = stats.number(0);
        before = stats.number(1);
        expanded = stats.number(2);
    }
    db.reset();
    auto review = fields({{"schema", "ghimera.unpack-outbox/1"},
                          {"source", report.str("sha256")},
                          {"root_id", sha256_hex(state.string())},
                          {"records_sha256", logical},
                          {"entries", count},
                          {"compressed_bytes", before},
                          {"expanded_bytes", expanded},
                          {"estimated_workspace", 2 * expanded + file.size}});
    const auto token = ai::content_digest_of(review);
    report.set("review", review);
    report.set("review_digest", token);
    if (args.size() != 4) return;
    need(args.at(2) == token, "queue review changed, preview again");
    if (!count) return;
    need(static_cast<long long>(fs::space(state).available) >= review.integer("estimated_workspace"),
         "insufficient space to unpack queue");
    db = open_database(path, true);
    outbox::install(db.get());
    auto execute = [&](const char* query) {
        need(sqlite3_exec(db.get(), query, nullptr, nullptr, nullptr) == SQLITE_OK,
             "queue conversion interrupted, audit and preview again");
    };
    // A failed check closes the connection with the transaction uncommitted.
    execute("BEGIN EXCLUSIVE");
    need(records(db.get(), true) == logical, "state changed before queue conversion");
    {
        Sql update(db.get(), "UPDATE native_outbox SET items=ghimera_rows(items) WHERE typeof(items)='blob'");
        need(!update.step() && sqlite3_changes64(db.get()) == count, "queue conversion count changed");
    }
    need(records(db.get()) == logical, "queue conversion changed evidence");
    execute("COMMIT");
    db.reset();
    sync_directory(state);
    report.set("applied", true);
    report.set("records_verified", true);
}

void compact_database(const fs::path& state, const std::vector<std::string>& args, Value& report) {
    const auto& method = args.at(2);
    const bool full = method == "full", incremental = method == "incremental";
    need(full || incremental || method == "reuse", "choose reuse, incremental or full");
    const auto minimum = positive(args.at(3)), budget = positive(args.at(4));
    const auto path = state / "watch-state.sqlite3";
    const auto wal = path.string() + "-wal";
    const FileUsage original(path), log(wal);
    const bool apply = args.size() == 7;
    auto db = open_database(path, false);
    const Geometry before(db.get());
    const auto logical = records(db.get());
    db.reset();

    // Bound each incremental pass to at most 4096 pages. Include the WAL,
    // pointer maps, internal pages and a checkpoint allowance in the estimate.
    constexpr long long reserve = 1 << 20;
    const auto overhead = reserve + 2 * log.size;
    const auto per_page = 8 * before.page_size;
    const auto limit = std::max(0LL, (budget - overhead) / per_page);
    const auto count = full ? before.free : incremental ? std::min({4096LL, before.free, limit}) : 0;
    const auto estimate = full          ? overhead + 4 * before.page_size * before.pages
                          : incremental ? overhead + per_page * count
                                        : 0;
    const auto space = fs::space(state).available;
    const auto temp = full ? fs::space(fs::temp_directory_path()).available : 0;
    const auto scratch = full ? reserve + 2 * before.page_size * before.pages : 0;
    std::string hold;
    if (method == "reuse")
        hold = "keep_for_reuse";
    else if (incremental && before.mode != 2)
        hold = "incremental_not_enabled";
    else if (minimum > before.free * before.page_size)
        hold = "below_minimum";
    else if (estimate > budget || count * before.page_size < minimum)
        hold = "rewrite_budget";
    else if (static_cast<uintmax_t>(estimate) > space || static_cast<uintmax_t>(scratch) > temp)
        hold = "insufficient_workspace";

    auto review = fields({{"schema", "ghimera.compaction/1"},
                          {"database", sha256_hex(path.string())},
                          {"snapshot", report.str("sha256")},
                          {"records_sha256", logical},
                          {"method", method},
                          {"before", before.summary()},
                          {"min_reclaim_bytes", minimum},
                          {"max_estimated_write_bytes", budget},
                          {"planned_pages", count},
                          {"estimated_write_bytes", estimate},
                          {"workspace_bytes", estimate},
                          {"temporary_bytes", scratch}});
    const auto token = ai::content_digest_of(review);
    report.set("review", std::move(review));
    report.set("review_digest", token);
    report.set("reason", hold.empty() ? "eligible" : hold);
    report.set("eligible", hold.empty());
    report.set("allocated_database_before", original.allocated);
    report.set("allocated_wal_before", log.allocated);
    report.set("available_bytes", space);
    if (full) report.set("temporary_available_bytes", temp);
    if (!apply) return;
    need(hold.empty() && token == args[5], "compaction held or review changed, preview again");
    db = open_database(path, true);
    need(Geometry(db.get()).summary() == before.summary() && records(db.get()) == logical,
         "data changed before compaction");
    const auto command = full ? "VACUUM" : "PRAGMA incremental_vacuum(" + std::to_string(count) + ")";
    need(sqlite3_exec(db.get(), command.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
         "database compaction interrupted, audit and preview again");
    auto check = [](void*, int n, char** values, char**) {
        return n != 3 || !values[0] || std::string_view(values[0]) != "0" ? 1 : 0;
    };
    need(sqlite3_exec(db.get(), "PRAGMA wal_checkpoint(TRUNCATE)", check, nullptr, nullptr) == SQLITE_OK,
         "checkpoint pending after compaction, stop readers and audit");
    db.reset();
    sync_directory(state);
    db = open_database(path, false);
    const Geometry after(db.get());
    need(records(db.get()) == logical, "data changed during compaction, preserve state for recovery");
    db.reset();
    const FileUsage updated(path), tail(wal);
    report.set("after", after.summary());
    report.set("records_verified", true);
    report.set("allocated_database_after", updated.allocated);
    report.set("allocated_wal_after", tail.allocated);
    report.set("database_bytes_released", original.size - updated.size);
    report.set("database_allocated_bytes_released", original.allocated - updated.allocated);
    report.set("wal_allocated_bytes_released", log.allocated - tail.allocated);
    report.set("applied", true);
}
}  // namespace ghn::ops
