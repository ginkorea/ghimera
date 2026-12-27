// Linux qualification binary. Aggregate only reviewed operation names and counters.
#include <sqlite3.h>
#include <sys/resource.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

namespace {
struct Sample {
    long long commits = 0, pages = 0, blocks = 0, micros = 0;
};

std::mutex report_lock;
struct Report {
    std::map<std::string, Sample> data;
    ~Report() {
        const char* directory = std::getenv("GHN_PROFILE_DIR");
        if (!directory || data.empty()) return;
        std::string path = std::string(directory) + "/profile-" + std::to_string(::getpid()) + ".tsv";
        if (auto* file = std::fopen(path.c_str(), "wx")) {
            for (const auto& [kind, s] : data)
                std::fprintf(file, "%s\t%lld\t%lld\t%lld\t%lld\n", kind.c_str(), s.commits, s.pages, s.blocks,
                             s.micros);
            std::fclose(file);
        }
    }
} report;

long long blocks() {
    rusage usage{};
    ::getrusage(RUSAGE_THREAD, &usage);
    return usage.ru_oublock;
}

int writes(sqlite3* db) {
    int current = 0, peak = 0;
    sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_WRITE, &current, &peak, 0);
    return current;
}

struct Cost {
    std::string_view operation;
    int priority = -1;
    sqlite3* db = nullptr;
    long long start = 0;
    int pages = 0;
    std::chrono::steady_clock::time_point began;

    void start_at(sqlite3* handle) {
        db = handle;
        operation = "other";
        priority = 0;
        start = blocks();
        pages = writes(handle);
        began = std::chrono::steady_clock::now();
    }

    void mark(int rank, std::string_view name) {
        if (rank > priority) {
            operation = name;
            priority = rank;
        }
    }

    void include(sqlite3_stmt* stmt) {
        std::string_view sql(sqlite3_sql(stmt));
        if (sql.starts_with("INSERT INTO native_outbox("))
            mark(8, "enqueue");
        else if (sql.starts_with("UPDATE native_outbox SET attempt"))
            mark(8, "prepare");
        else if (sql.starts_with("DELETE FROM native_outbox WHERE"))
            mark(8, "settle");
        else if (sql.starts_with("INSERT INTO requests"))
            mark(3, "pacing");
        else if (sql.starts_with("DELETE FROM requests"))
            mark(1, "expiry");
        else if (sql.starts_with("INSERT INTO items"))
            mark(4, "index");
        else if (sql.starts_with("INSERT INTO native_control(")) {
            auto* expanded = sqlite3_expanded_sql(stmt);
            if (!expanded) return;
            const std::string_view query(expanded);
            if (query.find("'idempotency:") != query.npos)
                mark(10, "admission");
            else if (query.find("'mission_requests'") != query.npos)
                mark(5, "debit");
            else if (query.find("'runs:") != query.npos) {
                if (query.find(R"("receipt":)") != query.npos || query.find(R"("receipt_gzip")") != query.npos)
                    mark(7, "receipt");
                else
                    mark(5, "run");
            } else if (query.find("'collections'") != query.npos)
                mark(2, "collection");
            else if (query.find("'configs'") != query.npos)
                mark(2, "config");
            else
                mark(1, "control");
            sqlite3_free(expanded);
        }
    }

    void stop() {
        if (!db) return;
        auto delta = writes(db) - pages;
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began);
        if (delta) {
            long long io = blocks() - start;
            std::lock_guard lock(report_lock);
            auto& row = report.data[std::string(operation)];
            ++row.commits;
            row.pages += delta;
            row.blocks += io;
            row.micros += elapsed.count();
        }
        db = nullptr;
    }
};
thread_local Cost transaction;
}  // namespace

extern "C" {
int __real_sqlite3_step(sqlite3_stmt*);
int __wrap_sqlite3_step(sqlite3_stmt* stmt) {
    if (sqlite3_stmt_readonly(stmt)) return __real_sqlite3_step(stmt);
    auto* db = sqlite3_db_handle(stmt);
    const bool alone = sqlite3_get_autocommit(db);
    Cost standalone;
    if (alone) standalone.start_at(db);
    (alone ? standalone : transaction).include(stmt);
    auto result = __real_sqlite3_step(stmt);
    if (alone) standalone.stop();
    return result;
}

int __real_sqlite3_exec(sqlite3*, const char*, sqlite3_callback, void*, char**);
int __wrap_sqlite3_exec(sqlite3* db, const char* sql, sqlite3_callback callback, void* arg, char** error) {
    const std::string_view command(sql);
    // The matrix varies geometry on fresh disposable databases. Keep SQLite's
    // journal and sync policy identical to the production process.
    if (const auto* format = std::getenv("GHN_PROFILE_LAYOUT");
        format && command.find("CREATE TABLE IF NOT EXISTS native_control") != command.npos) {
        std::string ddl(command);
        for (const auto* name : {"items", "native_control", "native_daily"}) {
            if (std::string_view(format).find(name) == command.npos) continue;
            const auto at = ddl.find(std::string("CREATE TABLE IF NOT EXISTS ") + name + " (");
            if (at == ddl.npos) return SQLITE_MISUSE;
            ddl.insert(ddl.find(';', at), " WITHOUT ROWID");
        }
        return __real_sqlite3_exec(db, ddl.c_str(), callback, arg, error);
    }
    if (command.starts_with("PRAGMA page_size=")) {
        const auto* name = sqlite3_db_filename(db, "main");
        const auto* size =
            std::getenv(name && std::string_view(name).ends_with("/operations.sqlite") ? "GHN_PROFILE_WORK_PAGE"
                                                                                       : "GHN_PROFILE_PAGE");
        if (size) {
            const std::string_view given(size);
            if (given != "512" && given != "1024" && given != "2048" && given != "4096") return SQLITE_MISUSE;
            return __real_sqlite3_exec(db, ("PRAGMA page_size=" + std::string(size)).c_str(), callback, arg, error);
        }
    }
    if (command.starts_with("PRAGMA wal_autocheckpoint=") && std::getenv("GHN_PROFILE_WAL")) return SQLITE_OK;
    if (command == "BEGIN IMMEDIATE") transaction.start_at(db);
    auto result = __real_sqlite3_exec(db, sql, callback, arg, error);
    if (command == "PRAGMA journal_mode=WAL" && result == SQLITE_OK) {
        const auto* value = std::getenv("GHN_PROFILE_WAL");
        if (value) {
            int pages = std::atoi(value);
            if (pages < 32 || pages > 65536) return SQLITE_MISUSE;
            return sqlite3_wal_autocheckpoint(db, pages);
        }
    }
    if (command == "COMMIT" || command == "ROLLBACK") transaction.stop();
    return result;
}
}
