// Linux qualification only. Interrupt the real implementation at durable boundaries.
#include <fcntl.h>
#include <linux/magic.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace {
const auto selected = []() -> std::string_view {
    if (const auto* point = std::getenv("GHN_FAULT")) return point;
    return {};
}();

bool descriptor_matches(int fd, std::string_view pattern) {
    char name[64], path[4096];
    std::snprintf(name, sizeof name, "/proc/self/fd/%d", fd);
    auto n = readlink(name, path, sizeof path);
    return n > 0 && std::string_view(path, n).find(pattern) != std::string_view::npos;
}

// Only the isolated GNU test link can take this path. The anonymous file
// keeps the private mount full until the kernel closes it on process death.
void exhaust() {
    struct statfs space{};
    const int proof = open("/pressure-proof", O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    const int fd = open("/trials", O_TMPFILE | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (proof < 0 || fd < 0 || fstatfs(fd, &space) || space.f_type != TMPFS_MAGIC ||
        space.f_blocks * space.f_bsize != 256U * 1024 * 1024)
        std::_Exit(70);
    const auto remaining = static_cast<off_t>(space.f_bavail * space.f_bsize);
    if (remaining && posix_fallocate(fd, 0, remaining)) std::_Exit(71);
    if (pwrite(fd, "!", 1, remaining) != -1 || errno != ENOSPC || fstatfs(fd, &space) || space.f_bavail) std::_Exit(72);
    // mkdirat also rejects a repeated cut. This separate mount survives SIGKILL.
    if (mkdirat(proof, selected.data(), 0700)) std::_Exit(73);
}

void interrupt(std::string_view when, std::string_view event) {
    if (event.empty() || !selected.starts_with(when) || selected.substr(when.size()) != event) return;
    if (std::getenv("GHN_FAULT_PRESSURE")) exhaust();
    std::raise(SIGKILL);
}

thread_local std::string_view pending;
std::string_view boundary(sqlite3_stmt* stmt) {
    std::string_view sql(sqlite3_sql(stmt));
    if (sql.starts_with("ALTER TABLE ") && sql.find(" RENAME TO ") != sql.npos) return "reader-layout";
    if (sql.starts_with("INSERT INTO native_outbox(")) return "enqueue";
    if (sql.starts_with("UPDATE native_outbox SET items=ghimera_rows")) return "unpack";
    if (sql.starts_with("DELETE FROM native_outbox WHERE")) return "ack";
    if (sql.starts_with("UPDATE publication_copy SET status=")) {
        auto* statement = sqlite3_expanded_sql(stmt);
        const bool finishing =
            statement && std::string_view(statement).find("status='removed'") != std::string_view::npos;
        sqlite3_free(statement);
        return finishing ? "copy-settle" : "copy-intent";
    }
    if (sql.starts_with("INSERT INTO publication_archive(")) return "archive-seal";
    if (sql.starts_with("UPDATE publication_archive SET confirmed=")) return "archive-ack";
    if (sql.starts_with("UPDATE publication_queue SET retirement=")) return "retirement-intent";
    if (sql.starts_with("UPDATE publication_queue SET retired_at=")) return "retirement-settle";
    if (sql.starts_with("INSERT INTO publication_queue(")) return "publication-queue";
    if (sql.starts_with("UPDATE publication_queue SET status='sending'")) return "publication-intent";
    if (sql.starts_with("UPDATE publication_queue SET status='published'")) return "publication-exposed";
    if (sql.starts_with("UPDATE publication_queue SET status='verified'")) return "publication-verified";
    if (!sql.starts_with("INSERT INTO native_control(")) return {};
    auto* expanded = sqlite3_expanded_sql(stmt);
    if (!expanded) return {};
    std::string_view query(expanded);
    std::string_view kind;
    if (query.find("'publication-transfer'") != query.npos) kind = "transfer";
    if (query.find("'artifact-import:") != query.npos && query.find("'cursor'") != query.npos) kind = "import";
    if (query.find("'artifact-download'") != query.npos) kind = "checkpoint";
    if (query.find("'api_quota_units'") != query.npos) kind = "debit";
    if (query.find("'runs:") != query.npos && query.find(R"("receipt":)") != query.npos) kind = "receipt";
    if (query.find("'runs:") != query.npos && query.find(R"("receipt_gzip")") != query.npos)
        kind = selected.ends_with("receipt") ? "receipt" : "compact";
    if (query.find("'idempotency:") != query.npos && query.find("'fault-key'") != query.npos) kind = "admit";
    if (query.find("'delegation-archived'") != query.npos) kind = "archive";
    if (query.find("'delegation-status'") != query.npos && query.find(R"("accepted")") != query.npos) kind = "return";
    sqlite3_free(expanded);
    return kind;
}
}  // namespace

extern "C" {
int __real_openat(int, const char*, int, ...);
int __wrap_openat(int parent, const char* name, int flags, ...) {
    const bool temporary = (flags & O_TMPFILE) == O_TMPFILE;
    if (temporary && (selected.ends_with("-local-fallback") ||
                      (selected.find("named-") != selected.npos && descriptor_matches(parent, "/portable/v1/")))) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (!temporary && !(flags & O_CREAT)) return __real_openat(parent, name, flags);
    va_list args;
    va_start(args, flags);
    auto mode = va_arg(args, mode_t);
    va_end(args);
    return __real_openat(parent, name, flags, mode);
}

ssize_t __real_write(int, const void*, size_t);
ssize_t __wrap_write(int fd, const void* data, size_t size) {
    if (descriptor_matches(fd, "/.ghimera-repack-") && descriptor_matches(fd, "/member")) {
        interrupt("before-", "repack-write");
        auto result = __real_write(fd, data, size);
        if (result > 0) interrupt("after-", "repack-write");
        return result;
    }
    if (!descriptor_matches(fd, "/.ghimera-snapshot-")) return __real_write(fd, data, size);
    if (selected == "quota" || selected == "size") {
        errno = selected == "quota" ? EDQUOT : EFBIG;
        return -1;
    }
    interrupt("before-", "write");
    auto result = __real_write(fd, data, size);
    if (result > 0) interrupt("after-", "write");
    return result;
}

size_t __real_fwrite(const void*, size_t, size_t, std::FILE*);
size_t __wrap_fwrite(const void* data, size_t size, size_t count, std::FILE* file) {
    if (!descriptor_matches(fileno(file), "/originals/.partial-")) return __real_fwrite(data, size, count, file);
    if (selected == "quota-original") {
        errno = EDQUOT;
        return 0;
    }
    interrupt("before-", "append");
    auto n = __real_fwrite(data, size, count, file);
    if (n == count) interrupt("after-", "append");
    return n;
}

int __real_unlinkat(int, const char*, int);
int __wrap_unlinkat(int fd, const char* path, int flags) {
    const auto retirement = std::string_view(path).ends_with(".items.jsonl.gz") ? "retirement-unlink"
                            : std::string_view(path).ends_with(".html.gz")      ? "retirement-original"
                                                                                : "";
    interrupt("before-", retirement);
    bool projection =
        descriptor_matches(fd, "/.ghimera-metadata") || std::string_view(path).ends_with(".evidence.json.gz");
    if (projection) interrupt("before-", "copy-unlink");
    auto result = __real_unlinkat(fd, path, flags);
    if (!result) interrupt("after-", retirement);
    if (projection && !result) interrupt("after-", "copy-unlink");
    return result;
}

int __real_fsync(int);
int __wrap_fsync(int fd) {
    if (selected.ends_with("named-sync") && descriptor_matches(fd, "/portable/v1/") &&
        descriptor_matches(fd, "/.ghimera-object-")) {
        interrupt("before-", "named-sync");
        auto result = __real_fsync(fd);
        if (!result) interrupt("after-", "named-sync");
        return result;
    }
    struct stat info{};
    if (selected.ends_with("original-sync") && descriptor_matches(fd, "/evidence/raw/") && !::fstat(fd, &info) &&
        S_ISDIR(info.st_mode)) {
        interrupt("before-", "original-sync");
        auto result = __real_fsync(fd);
        if (!result) interrupt("after-", "original-sync");
        return result;
    }
    const bool stalled_copy = (selected == "stall-copy" || selected == "stall-named-copy") &&
                              descriptor_matches(fd, "/portable/v1/") && descriptor_matches(fd, "/objects/") &&
                              !::fstat(fd, &info) && S_ISREG(info.st_mode);
    if (stalled_copy ||
        (selected == "stall-private" && descriptor_matches(fd, "/missions/") && descriptor_matches(fd, "/evidence/"))) {
        static std::atomic_flag first;
        if (!first.test_and_set()) {
            const auto* barrier = std::getenv("GHN_BARRIER");
            if (!barrier || mkdir(barrier, 0700)) std::_Exit(74);
            for (int i = 0; i < 2000 && !access(barrier, F_OK); ++i)
                usleep(10000);
            if (!access(barrier, F_OK)) std::_Exit(75);
        }
    }
    if (selected.ends_with("retirement-sync") && descriptor_matches(fd, "/out/external/") && !::fstat(fd, &info) &&
        S_ISDIR(info.st_mode)) {
        interrupt("before-", "retirement-sync");
        auto result = __real_fsync(fd);
        if (!result) interrupt("after-", "retirement-sync");
        return result;
    }
    if (selected.ends_with("copy-sync") && descriptor_matches(fd, "/.ghimera-metadata")) {
        interrupt("before-", "copy-sync");
        auto result = __real_fsync(fd);
        if (!result) interrupt("after-", "copy-sync");
        return result;
    }
    if (descriptor_matches(fd, "/.ghimera-repack-") && descriptor_matches(fd, "/member")) {
        interrupt("before-", "repack-sync");
        auto result = __real_fsync(fd);
        if (!result) interrupt("after-", "repack-sync");
        return result;
    }
    if (descriptor_matches(fd, "/originals/.partial-")) {
        interrupt("before-", "flush");
        auto result = __real_fsync(fd);
        if (!result) interrupt("after-", "flush");
        return result;
    }
    const bool reclaim = selected.ends_with("reclaim") && descriptor_matches(fd, "/originals");
    if (!reclaim && !descriptor_matches(fd, "/.ghimera-snapshot-")) return __real_fsync(fd);
    const auto event = reclaim ? "reclaim" : "sync";
    interrupt("before-", event);
    int result = __real_fsync(fd);
    if (!result) interrupt("after-", event);
    return result;
}

int __real_rename(const char*, const char*);
int __wrap_rename(const char* from, const char* to) {
    const std::string_view path(to);
    const char* event = "";
    if (selected.ends_with("-handoff") && path.find("/research/") != path.npos && path.ends_with(".json")) {
        char wire[65536];
        int fd = ::open(from, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        const auto n = ::read(fd, wire, sizeof wire);
        if (fd < 0 || n <= 0) std::_Exit(77);
        ::close(fd);
        const std::string_view text(wire, n);
        if (text.find(R"("phase":"handoff_pending")") != text.npos &&
            text.find(R"("handoff_attempts":1)") != text.npos && text.find(R"("archive":{)") != text.npos)
            event = "handoff";
    }
    if (selected.starts_with("after-witness-") || selected.starts_with("before-witness-")) {
        if (path.ends_with("/state/.ghimera-fenced")) event = "witness-writer";
        if (path.ends_with("/current.json")) {
            char wire[8192];
            int fd = ::open(from, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            const auto n = ::read(fd, wire, sizeof wire);
            if (fd < 0 || n <= 0) std::_Exit(76);
            ::close(fd);
            const std::string_view text(wire, n);
            if (text.find(R"("confirmed":true)") != text.npos)
                event = "witness-confirmation";
            else if (text.find(R"("action":"revoke")") != text.npos)
                event = "witness-release";
            else if (text.find(R"("action":"restore")") != text.npos)
                event = "witness-claim";
            else if (text.find(R"("sealed":true)") != text.npos)
                event = "witness-seal";
            else
                event = "witness-intent";
        }
    }
    interrupt("before-", event);
    auto result = __real_rename(from, to);
    if (!result) interrupt("after-", event);
    return result;
}

int __real_renameat2(int, const char*, int, const char*, unsigned);
int __wrap_renameat2(int from, const char* old, int to, const char* path, unsigned flags) {
    auto event = std::string_view(old).find("/.ghimera-snapshot-") != std::string_view::npos ? "publish" : "";
    if (std::string_view(old).find("/.ghimera-repack-") != std::string_view::npos) {
        event = std::string_view(old).ends_with("/data")    ? "repack-publish"
                : std::string_view(path).ends_with("/seal") ? "repack-seal"
                                                            : "repack-member";
    }
    if (std::string_view(path).ends_with(".items.jsonl.gz"))
        event = selected.ends_with("-local-fallback") ? "local-fallback" : "deliver";
    if (std::string_view(path).ends_with("/decision.sha256")) event = "witness-vote";
    if (std::string_view(path).find("/.shipped/") != std::string_view::npos) event = "archive-batch";
    if (std::string_view(old).ends_with(".prepared") && std::string_view(path).ends_with(".json")) event = "release";
    if (std::string_view(old).ends_with(".json") && std::string_view(path).ends_with(".retired")) event = "retire";
    interrupt("before-", event);
    int result = __real_renameat2(from, old, to, path, flags);
    if (!result) interrupt("after-", event);
    return result;
}

int __real_linkat(int, const char*, int, const char*, int);
int __wrap_linkat(int from, const char* old, int to, const char* path, int flags) {
    if (descriptor_matches(to, "/archive/v1/") || descriptor_matches(to, "/restore/a/news/complete")) {
        const auto operation = descriptor_matches(to, "/archive/v1/tables")     ? "archive-member"
                               : descriptor_matches(to, "/archive/v1/complete") ? "archive-manifest"
                                                                                : "archive-restore";
        interrupt("before-", operation);
        const auto rc = __real_linkat(from, old, to, path, flags);
        if (!rc) interrupt("after-", operation);
        return rc;
    }
    if (std::string_view(old).starts_with("/proc/self/fd/") && descriptor_matches(to, "/portable/v1/")) {
        auto leaf = std::string_view(path);
        const bool named = selected.find("named-") != selected.npos;
        const auto kind = leaf == "producer.json"   ? named ? "named-stream-owner" : "stream-owner"
                          : leaf.ends_with(".json") ? named ? "named-completion" : "completion"
                          : named                   ? "named-recipient-payload"
                                                    : "recipient-payload";
        interrupt("before-", kind);
        const auto rc = __real_linkat(from, old, to, path, flags);
        if (!rc) interrupt("after-", kind);
        return rc;
    }
    if (std::string_view(path).ends_with(".items.jsonl.gz")) {
        interrupt("before-", "deliver");
        const auto rc = __real_linkat(from, old, to, path, flags);
        if (!rc) interrupt("after-", "deliver");
        return rc;
    }
    bool publish = std::string_view(old).starts_with(".partial-");
    if (publish) interrupt("before-", "original");
    int result = __real_linkat(from, old, to, path, flags);
    if (!result && publish) interrupt("after-", "original");
    return result;
}

int __real_link(const char*, const char*);
int __wrap_link(const char* from, const char* dest) {
    auto event = std::string_view(dest).ends_with(".items.jsonl.gz") ? "deliver" : "";
    if (std::string_view(dest).ends_with(".json") && !std::string_view(dest).ends_with("/producer.json"))
        event = "completion";
    interrupt("before-", event);
    int result = __real_link(from, dest);
    if (!result) interrupt("after-", event);
    return result;
}

int __real_sqlite3_step(sqlite3_stmt*);
int __wrap_sqlite3_step(sqlite3_stmt* stmt) {
    auto event = boundary(stmt);
    if (event == "archive-ack" && selected.ends_with("archive-readback")) {
        interrupt("before-", "archive-readback");
        const auto result = __real_sqlite3_step(stmt);
        if (result == SQLITE_DONE) interrupt("after-", "archive-readback");
        return result;
    }
    if (!event.empty() && selected.ends_with(event)) {
        if (sqlite3_get_autocommit(sqlite3_db_handle(stmt))) {
            interrupt("before-", event);
            auto result = __real_sqlite3_step(stmt);
            if (result == SQLITE_DONE) interrupt("after-", event);
            return result;
        }
        pending = event;
    }
    return __real_sqlite3_step(stmt);
}

int __real_sqlite3_exec(sqlite3*, const char*, sqlite3_callback, void*, char**);
int __wrap_sqlite3_exec(sqlite3* db, const char* sql, sqlite3_callback callback, void* arg, char** error) {
    std::string_view command(sql);
    const auto operation = command == "VACUUM"                                 ? "vacuum"
                           : command.starts_with("PRAGMA incremental_vacuum(") ? "incremental"
                           : command == "PRAGMA wal_checkpoint(TRUNCATE)"      ? "vacuum-sync"
                                                                               : "";
    if (*operation && selected.ends_with(operation)) {
        interrupt("before-", operation);
        const auto rc = __real_sqlite3_exec(db, sql, callback, arg, error);
        if (rc == SQLITE_OK) interrupt("after-", operation);
        return rc;
    }
    if (command == "ROLLBACK") pending = {};
    if (command != "COMMIT") return __real_sqlite3_exec(db, sql, callback, arg, error);
    auto event = pending;
    pending = {};
    interrupt("before-", event);
    auto result = __real_sqlite3_exec(db, sql, callback, arg, error);
    if (result == SQLITE_OK) interrupt("after-", event);
    return result;
}
}
