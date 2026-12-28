// Strings with Python's semantics where digests depend on them, hashing, gzip, time, files.
#pragma once
#include <cstdio>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct evp_md_ctx_st;

namespace ghn {

// ── text (UTF-8) ────────────────────────────────────────────────────────────
// Python str.split() with no argument: Unicode whitespace runs, empty parts dropped.
std::vector<std::string> py_split(const std::string& s);
// " ".join(s.split())
std::string collapse(const std::string& s);
// Python str.splitlines() (no keepends).
std::vector<std::string> py_splitlines(const std::string& s);
// str.strip() (Unicode whitespace).
std::string py_strip(const std::string& s);
bool is_py_space(uint32_t cp);
std::string ascii_lower(std::string s);
std::string utf8_casefold(const std::string& s);
// unicodedata.normalize("NFKC", s)
std::string utf8_nfkc(const std::string& s);
bool starts_with(const std::string& s, const std::string& prefix);
bool ends_with(const std::string& s, const std::string& suffix);
std::vector<std::string> split(const std::string& s, char sep);
std::string join(const std::vector<std::string>& parts, const std::string& sep);
std::string replace_all(std::string s, const std::string& from, const std::string& to);
// UTF-8 decode/encode helpers.
std::vector<uint32_t> utf8_decode(const std::string& s);
std::string utf8_encode(uint32_t cp);
std::string utf8_encode(const std::vector<uint32_t>& cps);
// Length in code points (Python len()).
size_t py_len(const std::string& s);
// The first n code points.
std::string py_prefix(const std::string& s, size_t n);
// NFKC for what dates need: full-width ASCII (U+FF01-FF5E) and U+3000 to ASCII.
std::string nfkc_lite(const std::string& s);
// Replace invalid UTF-8 sequences with U+FFFD (Python's errors="replace").
std::string utf8_sanitize(const std::string& s);

// ── hashing and encoding ────────────────────────────────────────────────────
std::string sha256_hex(const std::string& data);
std::string hex(const unsigned char* data, size_t n);
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    bool update(std::string_view data) noexcept;
    std::string finish();

private:
    evp_md_ctx_st* context_;
};
// Deterministic gzip: no file name, mtime 0, OS 255, level 6 (Python gzip.GzipFile(mtime=0)).
std::string gzip_deterministic(const std::string& data);
std::string gunzip(const std::string& data);

// ── time ────────────────────────────────────────────────────────────────────
double now_seconds();
// datetime.fromtimestamp(t, UTC).isoformat().replace("+00:00", "Z")
std::string utc_iso(double t);
// YYYYMMDDTHHMMSSZ
std::string utc_stamp(double t);
// UTC day YYYY-MM-DD and its path form YYYY/MM/DD.
std::string utc_day(double t);
// Parse an ISO-8601 instant with offset ("Z" or ±HH:MM) to epoch seconds.
std::optional<double> parse_instant(const std::string& s);

// ── files ───────────────────────────────────────────────────────────────────
std::string read_file(const std::string& path);
// Staged files remain private until the caller verifies and publishes them.
void write_all(int fd, std::string_view data);
void read_exact(std::FILE* file, uint64_t bytes, const std::function<void(std::string_view)>& consume);
// Write to a temporary name in the same directory and rename (mode applied before rename).
void write_file_atomic(const std::string& path, const std::string& data, unsigned mode = 0600);
// Create exclusively; false when the path exists.
bool create_exclusive(const std::string& path, const std::string& data, unsigned mode = 0600);
bool create_exclusive(const std::string& path, std::FILE* data, uint64_t bytes, unsigned mode = 0600);
using File = std::unique_ptr<std::FILE, int (*)(std::FILE*)>;
File anonymous_file(const std::string& directory);
void reset_file(std::FILE* file);
void seek_file(std::FILE* file, uint64_t offset = 0);
std::string read_file_at(std::FILE* file, uint64_t offset, size_t count);
std::string sha256_file(std::FILE* file, uint64_t bytes);
// Only inside an unpublished, private tree. The caller syncs each complete
// directory, verifies the whole tree, then publishes it with a single rename.
std::string stage_snapshot_file(const std::string& path, std::FILE* file, uint64_t bytes);
void make_dirs(const std::string& path, unsigned mode = 0700);
bool path_exists(const std::string& path);

// Environment, never echoed.
std::string env(const char* name);

}  // namespace ghn
