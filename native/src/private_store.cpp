#include "private_store.hpp"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>

#include "rx.hpp"

namespace ghn {

namespace {

[[noreturn]] void fail(const std::string& what, const std::string& path) {
    const int why = errno;
    throw DatabaseError(what + " " + std::filesystem::path(path).filename().string() + " failed: " + std::strerror(why));
}

void check_private(const struct stat& info, bool directory, const std::string& path) {
    const auto name = std::filesystem::path(path).filename().string();
    if (directory ? !S_ISDIR(info.st_mode) : !S_ISREG(info.st_mode)) throw PrivateStoreError(name + " is not a real " + (directory ? "directory" : "file"));
    if (info.st_uid != ::getuid()) throw PrivateStoreError(name + " belongs to another user");
    if (info.st_mode & 077) throw PrivateStoreError(name + " can be opened by other users; it needs mode " + (directory ? "700" : "600"));
    if (!directory && info.st_nlink != 1) throw PrivateStoreError(name + " has a second name");
}

bool identical(const struct stat& a, const struct stat& b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

}  // namespace

void Descriptor::reset(int fd) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = fd;
}

void refuse_symlinks(const std::string& path) {
    for (std::filesystem::path part = path; !part.empty(); part = part.parent_path()) {
        std::error_code ignored;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(part, ignored)))
            throw PrivateStoreError("path component " + part.filename().string() + " is a symlink");
        if (part == part.parent_path()) break;
    }
}

void require_unfenced(const std::string& directory) {
    struct stat entry{};
    if (!::lstat((directory + "/" + recovery_fence).c_str(), &entry) || errno != ENOENT)
        throw PrivateStoreError("store fenced for recovery or unavailable");
}

void check_private_directory(const std::string& path) {
    struct stat info;
    if (::lstat(path.c_str(), &info)) fail("reading", path);
    check_private(info, true, path);
}

void sync_directory(const std::string& path) {
    const Descriptor directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!directory || ::fsync(directory.get())) fail("syncing", path);
}

Descriptor open_private_file(const std::string& path, int flags, long long most_bytes) {
    Descriptor file(::open(path.c_str(), flags | O_NOFOLLOW | O_CLOEXEC));
    struct stat info;
    if (!file || ::fstat(file.get(), &info)) fail("opening", path);
    check_private(info, false, path);
    if (info.st_size > most_bytes) throw PrivateStoreError(std::filesystem::path(path).filename().string() + " is over its size limit");
    return file;
}

std::string read_private_file(const std::string& path, long long most_bytes) {
    const auto file = open_private_file(path, O_RDONLY, most_bytes);
    std::string data;
    char part[65536];
    for (;;) {
        const auto got = ::read(file.get(), part, sizeof part);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) fail("reading", path);
        if (!got) return data;
        data.append(part, static_cast<size_t>(got));
        if (static_cast<long long>(data.size()) > most_bytes) throw PrivateStoreError(std::filesystem::path(path).filename().string() + " is over its size limit");
    }
}

void write_and_sync(int fd, const std::string& data) {
    for (size_t at = 0; at < data.size();) {
        const auto wrote = ::write(fd, data.data() + at, data.size() - at);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) fail("writing", "the record");
        at += static_cast<size_t>(wrote);
    }
    if (::fsync(fd)) fail("syncing", "the record");
}

void write_private_file_once(const std::string& path, const std::string& data) {
    const auto parent = std::filesystem::path(path).parent_path().string();
    std::string staging = parent + "/.pending-XXXXXX";
    Descriptor file(::mkostemp(staging.data(), O_CLOEXEC));
    if (!file) fail("writing", path);
    try {
        write_and_sync(file.get(), data);
        if (::link(staging.c_str(), path.c_str())) fail("naming", path);
    } catch (...) {
        ::unlink(staging.c_str());
        throw;
    }
    ::unlink(staging.c_str());
    sync_directory(parent);
}

Sql::Sql(sqlite3* db, const std::string& statement) {
    if (sqlite3_prepare_v2(db, statement.c_str(), -1, &statement_, nullptr) != SQLITE_OK) throw DatabaseError(sqlite3_errmsg(db));
}
Sql::~Sql() { sqlite3_finalize(statement_); }
Sql& Sql::text(const std::string& value) {
    sqlite3_bind_text64(statement_, ++bound_, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
    return *this;
}
Sql& Sql::blob(const std::string& value) {
    sqlite3_bind_blob64(statement_, ++bound_, value.data(), value.size(), SQLITE_TRANSIENT);
    return *this;
}
Sql& Sql::integer(long long value) {
    sqlite3_bind_int64(statement_, ++bound_, value);
    return *this;
}
Sql& Sql::real(double value) {
    sqlite3_bind_double(statement_, ++bound_, value);
    return *this;
}
Sql& Sql::null() {
    sqlite3_bind_null(statement_, ++bound_);
    return *this;
}
bool Sql::step() {
    const int result = sqlite3_step(statement_);
    if (result == SQLITE_ROW) return true;
    if (result == SQLITE_DONE) return false;
    throw DatabaseError(sqlite3_errmsg(sqlite3_db_handle(statement_)));
}
std::string Sql::bytes(int column) const {
    const auto* data = static_cast<const char*>(sqlite3_column_blob(statement_, column));
    return data ? std::string(data, static_cast<size_t>(sqlite3_column_bytes(statement_, column))) : std::string();
}
long long Sql::number(int column) const { return sqlite3_column_int64(statement_, column); }
double Sql::real_at(int column) const { return sqlite3_column_double(statement_, column); }
bool Sql::null(int column) const { return sqlite3_column_type(statement_, column) == SQLITE_NULL; }

PrivateDatabase::PrivateDatabase(const std::string& directory, const std::string& name, double timeout_seconds, bool create)
    : path_(directory), name_(name) {
    static const Regex plain(R"(\A[a-z][a-z0-9_-]*\.sqlite\Z)");
    if (directory.size() < 2 || directory[0] != '/' || !plain.search(name) || !(timeout_seconds > 0) || !std::isfinite(timeout_seconds))
        throw PrivateStoreError("a private database needs an absolute directory, a name and a timeout");
    refuse_symlinks(path_);
    if (create && ::mkdir(path_.c_str(), 0700)) fail("making", path_);
    directory_.reset(::open(path_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!directory_) fail("opening", path_);
    require_unfenced(path_);
    check();
    file_.reset(::openat(directory_.get(), name.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0600));
    if (!file_) fail("opening", name);
    check();
    const auto held = "/proc/self/fd/" + std::to_string(directory_.get()) + "/" + name;
    const int opened = sqlite3_open_v2(held.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr);
    try {
        if (opened != SQLITE_OK) throw DatabaseError("cannot open " + name);
        sqlite3_busy_timeout(db_, static_cast<int>(std::min(timeout_seconds * 1000, 2e9)));
        script("PRAGMA foreign_keys=ON; PRAGMA trusted_schema=OFF; PRAGMA synchronous=FULL;");
    } catch (...) {
        sqlite3_close(db_);
        throw;
    }
}

PrivateDatabase::~PrivateDatabase() { sqlite3_close(db_); }

void PrivateDatabase::check() const {
    refuse_symlinks(path_);
    struct stat held, named;
    if (::fstat(directory_.get(), &held) || ::lstat(path_.c_str(), &named)) fail("checking", path_);
    check_private(held, true, path_);
    if (!identical(held, named)) throw PrivateStoreError("the storage directory was replaced");
    if (!file_) return;
    if (::fstat(file_.get(), &held) || ::fstatat(directory_.get(), name_.c_str(), &named, AT_SYMLINK_NOFOLLOW)) fail("checking", name_);
    check_private(held, false, name_);
    if (!identical(held, named)) throw PrivateStoreError("the database file was replaced");
}

void PrivateDatabase::script(const std::string& statements) {
    if (sqlite3_exec(db_, statements.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) throw DatabaseError(sqlite3_errmsg(db_));
}

int PrivateDatabase::changes() const { return sqlite3_changes(db_); }

void PrivateDatabase::transaction(const std::function<void()>& work) {
    check();
    script("BEGIN IMMEDIATE");
    try {
        work();
        check();
        script("COMMIT");
    } catch (...) {
        if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void PrivateDatabase::seal_directory() {
    check();
    if (::fsync(directory_.get())) fail("syncing", path_);
    sync_directory(std::filesystem::path(path_).parent_path().string());
}

bool PrivateDatabase::take_writer() {
    if (writer_) return true;
    check();
    Descriptor lock(::openat(directory_.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!lock) fail("locking", path_);
    if (::flock(lock.get(), LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) return false;
        fail("locking", path_);
    }
    writer_ = std::move(lock);
    return true;
}

void PrivateDatabase::alone(const std::function<void()>& work) {
    if (!take_writer()) throw DatabaseError("another process works on " + path_);
    struct End { PrivateDatabase& database; ~End() { database.release_writer(); } } end{*this};
    work();
}

bool PrivateDatabase::exists(const std::string& directory, const std::string& name) {
    struct stat ignored;
    return ::lstat((directory + "/" + name).c_str(), &ignored) == 0;
}

}  // namespace ghn
