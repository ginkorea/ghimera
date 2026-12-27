// Files and databases that only this user may read, held open by identity: a path that turns into a
// symlink, changes owner or mode, or is swapped for another file is refused at the next use.
#pragma once
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>

struct sqlite3;
struct sqlite3_stmt;

namespace ghn {

class PrivateStoreError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct DatabaseError : PrivateStoreError {  // busy, full or unreadable: worth another try
    using PrivateStoreError::PrivateStoreError;
};

class Descriptor {
public:
    explicit Descriptor(int fd = -1) : fd_(fd) {}
    ~Descriptor() { reset(); }
    Descriptor(Descriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Descriptor& operator=(Descriptor&& other) noexcept {
        reset(std::exchange(other.fd_, -1));
        return *this;
    }
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
    void reset(int fd = -1);

private:
    int fd_;
};

inline constexpr const char* recovery_fence = ".ghimera-fenced";
void require_unfenced(const std::string& directory);
void refuse_symlinks(const std::string& path);      // in any part of the path
void check_private_directory(const std::string& path);
void sync_directory(const std::string& path);
Descriptor open_private_file(const std::string& path, int flags, long long most_bytes);
std::string read_private_file(const std::string& path, long long most_bytes);
void write_and_sync(int fd, const std::string& data);
// A new file, complete or absent, never replaced.
void write_private_file_once(const std::string& path, const std::string& data);

class Sql {
public:
    Sql(sqlite3* db, const std::string& statement);
    ~Sql();
    Sql(const Sql&) = delete;
    Sql& operator=(const Sql&) = delete;
    Sql& text(const std::string& value);
    Sql& blob(const std::string& value);
    Sql& integer(long long value);
    Sql& real(double value);
    Sql& null();
    bool step();
    void run() { while (step()) {} }
    std::string bytes(int column) const;  // text or blob
    long long number(int column) const;
    bool null(int column) const;
    double real_at(int column) const;

private:
    sqlite3_stmt* statement_ = nullptr;
    int bound_ = 0;
};

class PrivateDatabase {
public:
    // `create` makes the directory too, and refuses one that exists.
    PrivateDatabase(const std::string& directory, const std::string& name, double timeout_seconds, bool create);
    ~PrivateDatabase();
    PrivateDatabase(const PrivateDatabase&) = delete;
    PrivateDatabase& operator=(const PrivateDatabase&) = delete;

    sqlite3* db() const { return db_; }
    void check() const;
    void script(const std::string& statements);
    Sql query(const std::string& statement) { return Sql(db_, statement); }
    int changes() const;
    void transaction(const std::function<void()>& work);
    void seal_directory();  // after the first schema is committed
    // The one writer. False when another process or handle has it.
    bool take_writer();
    bool writing() const { return static_cast<bool>(writer_); }
    void release_writer() { writer_.reset(); }
    void alone(const std::function<void()>& work);  // as the one writer
    static bool exists(const std::string& directory, const std::string& name);

private:
    std::string path_, name_;
    Descriptor directory_, file_, writer_;
    sqlite3* db_ = nullptr;
};

}  // namespace ghn
