#include "util.hpp"

#include "durable_links.hpp"
#include "private_store.hpp"

#include <array>
#include <functional>
#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace ghn {

std::vector<uint32_t> utf8_decode(const std::string& s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) { out.push_back(c); ++i; continue; }
        int extra = (c >= 0xF0 && c < 0xF8) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC2) ? 1 : -1;
        if (c >= 0xF8) extra = -1;
        if (extra < 0 || i + static_cast<size_t>(extra) >= s.size()) {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        uint32_t cp = c & (0x3Fu >> extra);
        bool ok = true;
        for (int k = 1; k <= extra; ++k) {
            unsigned char cc = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok || (extra == 2 && cp < 0x800) || (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp < 0xE000)) {
            out.push_back(0xFFFD);
            ++i;
            continue;
        }
        out.push_back(cp);
        i += static_cast<size_t>(extra) + 1;
    }
    return out;
}

std::string utf8_encode(uint32_t cp) {
    std::string out;
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return out;
}

std::string utf8_encode(const std::vector<uint32_t>& cps) {
    std::string out;
    out.reserve(cps.size());
    for (uint32_t cp : cps) out += utf8_encode(cp);
    return out;
}

std::string utf8_sanitize(const std::string& s) { return utf8_encode(utf8_decode(s)); }

bool is_py_space(uint32_t cp) {
    // str.isspace(): Unicode White_Space plus the ASCII separators Python counts.
    switch (cp) {
        case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x1C: case 0x1D: case 0x1E:
        case 0x1F: case 0x20: case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029:
        case 0x202F: case 0x205F: case 0x3000:
            return true;
        default:
            return cp >= 0x2000 && cp <= 0x200A;
    }
}

std::vector<std::string> py_split(const std::string& s) {
    std::vector<std::string> parts;
    std::vector<uint32_t> cur;
    for (uint32_t cp : utf8_decode(s)) {
        if (is_py_space(cp)) {
            if (!cur.empty()) { parts.push_back(utf8_encode(cur)); cur.clear(); }
        } else {
            cur.push_back(cp);
        }
    }
    if (!cur.empty()) parts.push_back(utf8_encode(cur));
    return parts;
}

std::string collapse(const std::string& s) { return join(py_split(s), " "); }

std::vector<std::string> py_splitlines(const std::string& s) {
    std::vector<std::string> lines;
    std::vector<uint32_t> cps = utf8_decode(s);
    std::vector<uint32_t> cur;
    for (size_t i = 0; i < cps.size(); ++i) {
        uint32_t cp = cps[i];
        bool brk = cp == 0x0A || cp == 0x0D || cp == 0x0B || cp == 0x0C || cp == 0x1C || cp == 0x1D ||
                   cp == 0x1E || cp == 0x85 || cp == 0x2028 || cp == 0x2029;
        if (!brk) { cur.push_back(cp); continue; }
        lines.push_back(utf8_encode(cur));
        cur.clear();
        if (cp == 0x0D && i + 1 < cps.size() && cps[i + 1] == 0x0A) ++i;
    }
    if (!cur.empty()) lines.push_back(utf8_encode(cur));
    return lines;
}

std::string py_strip(const std::string& s) {
    std::vector<uint32_t> cps = utf8_decode(s);
    size_t a = 0, b = cps.size();
    while (a < b && is_py_space(cps[a])) ++a;
    while (b > a && is_py_space(cps[b - 1])) --b;
    return utf8_encode(std::vector<uint32_t>(cps.begin() + static_cast<long>(a), cps.begin() + static_cast<long>(b)));
}

std::string ascii_lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

namespace {

struct FoldRange { uint32_t first, last; int delta; unsigned stride; };
struct FoldExpansion { uint32_t codepoint, into[3]; };

#include "casefold.inc"

}  // namespace

std::string utf8_casefold(const std::string& s) {
    if (std::all_of(s.begin(), s.end(), [](unsigned char c) { return c < 128; })) return ascii_lower(s);
    std::string out;
    out.reserve(s.size());
    for (const auto cp : utf8_decode(s)) {
        auto range = std::lower_bound(std::begin(fold_ranges), std::end(fold_ranges), cp,
                                      [](const FoldRange& row, uint32_t code) { return row.last < code; });
        if (range != std::end(fold_ranges) && cp >= range->first && (cp - range->first) % range->stride == 0) {
            out += utf8_encode(static_cast<uint32_t>(static_cast<int>(cp) + range->delta));
            continue;
        }
        auto expansion = std::lower_bound(std::begin(fold_expansions), std::end(fold_expansions), cp,
                                          [](const FoldExpansion& row, uint32_t code) { return row.codepoint < code; });
        if (expansion != std::end(fold_expansions) && expansion->codepoint == cp) {
            for (const auto value : expansion->into)
                if (value) out += utf8_encode(value);
        } else out += utf8_encode(cp);
    }
    return out;
}

bool starts_with(const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0 && s.size() >= p.size(); }
bool ends_with(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) { out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    out.push_back(cur);
    return out;
}

std::string join(const std::vector<std::string>& parts, const std::string& sep) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += sep;
        out += parts[i];
    }
    return out;
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

size_t py_len(const std::string& s) { return utf8_decode(s).size(); }

std::string py_prefix(const std::string& s, size_t n) {
    std::vector<uint32_t> cps = utf8_decode(s);
    if (cps.size() <= n) return s;
    cps.resize(n);
    return utf8_encode(cps);
}

std::string nfkc_lite(const std::string& s) {
    std::vector<uint32_t> cps = utf8_decode(s);
    for (uint32_t& cp : cps) {
        if (cp >= 0xFF01 && cp <= 0xFF5E) cp = cp - 0xFF01 + 0x21;
        else if (cp == 0x3000) cp = 0x20;
    }
    return utf8_encode(cps);
}

std::string hex(const unsigned char* data, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string out(n * 2, '0');
    for (size_t i = 0; i < n; ++i) {
        out[2 * i] = digits[data[i] >> 4];
        out[2 * i + 1] = digits[data[i] & 0xF];
    }
    return out;
}

std::string sha256_hex(const std::string& data) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_Digest(data.data(), data.size(), md, &len, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("sha256 failed");
    return hex(md, len);
}

Sha256::Sha256() : context_(EVP_MD_CTX_new()) {
    if (context_ && EVP_DigestInit_ex(context_, EVP_sha256(), nullptr) == 1) return;
    EVP_MD_CTX_free(context_);
    throw std::runtime_error("cannot initialize SHA-256");
}

Sha256::~Sha256() { EVP_MD_CTX_free(context_); }

bool Sha256::update(std::string_view data) noexcept {
    return EVP_DigestUpdate(context_, data.data(), data.size()) == 1;
}

std::string Sha256::finish() {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_DigestFinal_ex(context_, md, &len) != 1) throw std::runtime_error("SHA-256 finalization failed");
    return hex(md, len);
}
std::string gzip_deterministic(const std::string& data) {
    if (data.size() > UINT_MAX - UINT_MAX / 16)
        throw std::length_error("gzip input exceeds single-buffer limit");
    z_stream zs{};
    if (deflateInit2(&zs, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        throw std::runtime_error("gzip: deflateInit2 failed");
    gz_header header{};
    header.time = 0;
    header.os = 255;  // unknown, as Python's gzip module writes
    header.name = nullptr;
    deflateSetHeader(&zs, &header);
    std::string out;
    out.resize(deflateBound(&zs, static_cast<uLong>(data.size())) + 64);
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    zs.avail_in = static_cast<uInt>(data.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = deflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END) {
        deflateEnd(&zs);
        throw std::runtime_error("gzip: deflate did not finish");
    }
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

std::string gunzip(const std::string& data) {
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK) throw std::runtime_error("gunzip: init failed");
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    zs.avail_in = static_cast<uInt>(data.size());
    std::string out;
    char buf[65536];
    int rc;
    do {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof buf;
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            inflateEnd(&zs);
            throw std::runtime_error("gunzip: corrupt data");
        }
        out.append(buf, sizeof buf - zs.avail_out);
    } while (rc != Z_STREAM_END);
    inflateEnd(&zs);
    return out;
}

double now_seconds() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
}

namespace {
struct tm utc_tm(double t, long* micros) {
    double whole = static_cast<double>(static_cast<long long>(t));
    if (whole > t) whole -= 1;
    long us = static_cast<long>((t - whole) * 1e6 + 0.5);
    time_t secs = static_cast<time_t>(whole);
    if (us >= 1000000) { us -= 1000000; secs += 1; }
    struct tm tm{};
    gmtime_r(&secs, &tm);
    if (micros) *micros = us;
    return tm;
}
}  // namespace

std::string utc_iso(double t) {
    long us = 0;
    struct tm tm = utc_tm(t, &us);
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    std::string out = buf;
    if (us) {
        std::snprintf(buf, sizeof buf, ".%06ld", us);
        out += buf;
    }
    return out + "Z";
}

std::string utc_stamp(double t) {
    struct tm tm = utc_tm(t, nullptr);
    char buf[80];
    std::snprintf(buf, sizeof buf, "%04d%02d%02dT%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::string utc_day(double t) {
    struct tm tm = utc_tm(t, nullptr);
    char buf[40];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

std::optional<double> parse_instant(const std::string& s) {
    int y, mo, d, h = 0, mi = 0, se = 0;
    if (s.size() < 10 || std::sscanf(s.c_str(), "%4d-%2d-%2d", &y, &mo, &d) != 3) return std::nullopt;
    size_t i = 10;
    double frac = 0;
    if (i < s.size() && (s[i] == 'T' || s[i] == ' ')) {
        if (std::sscanf(s.c_str() + i + 1, "%2d:%2d", &h, &mi) != 2) return std::nullopt;
        i += 6;
        if (i < s.size() && s[i] == ':') {
            if (std::sscanf(s.c_str() + i + 1, "%2d", &se) != 1) return std::nullopt;
            i += 3;
            if (i < s.size() && s[i] == '.') {
                size_t j = i + 1;
                double scale = 0.1;
                while (j < s.size() && s[j] >= '0' && s[j] <= '9') { frac += (s[j] - '0') * scale; scale /= 10; ++j; }
                i = j;
            }
        }
    } else {
        return std::nullopt;  // an instant carries a time and an offset
    }
    int offset = 0;
    if (i < s.size() && s[i] == 'Z') { ++i; }
    else if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
        int oh = 0, om = 0;
        int sign = s[i] == '-' ? -1 : 1;
        std::string rest = s.substr(i + 1);
        rest.erase(std::remove(rest.begin(), rest.end(), ':'), rest.end());
        if (rest.size() < 4 || std::sscanf(rest.c_str(), "%2d%2d", &oh, &om) != 2) return std::nullopt;
        offset = sign * (oh * 3600 + om * 60);
        i = s.size();
    } else {
        return std::nullopt;
    }
    if (i != s.size()) return std::nullopt;
    struct tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = se;
    time_t secs = timegm(&tm);
    return static_cast<double>(secs - offset) + frac;
}

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("short write to staged object");
        data.remove_prefix(static_cast<size_t>(n));
    }
}

void read_exact(std::FILE* file, uint64_t bytes, const std::function<void(std::string_view)>& consume) {
    seek_file(file);
    std::array<char, 65536> block;
    while (bytes) {
        const auto n = std::fread(block.data(), 1, std::min<uint64_t>(block.size(), bytes), file);
        if (!n) throw std::runtime_error("short read of object");
        consume(std::string_view(block.data(), n));
        bytes -= n;
    }
    if (std::fgetc(file) != EOF || std::ferror(file)) throw std::runtime_error("object length mismatch");
}

namespace {

enum class Publication { exclusive, replace };

// A named fallback must never replace a concurrent publisher's object.
// Prefer a single rename, so even a crash immediately afterwards leaves
// only one link to a completed immutable object.
bool install_new(const std::string& scratch, const std::string& path) {
    if (::renameat2(AT_FDCWD, scratch.c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE) == 0) return true;
    if (errno != EEXIST && errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP)
        throw std::runtime_error("cannot install staged object");
    bool created = false;
    if (errno != EEXIST) {
        created = ::link(scratch.c_str(), path.c_str()) == 0;
        if (!created && errno != EEXIST) throw std::runtime_error("cannot publish staged object");
    }
    if (::unlink(scratch.c_str())) throw std::runtime_error("cannot remove staged object");
    return created;
}

bool publish_object(const std::string& path, unsigned mode, Publication policy,
                    const std::function<void(int)>& write_object, int shared_parent = -1) {
    const auto slash = path.rfind('/');
    const std::string parent = slash == std::string::npos ? "." : path.substr(0, slash + 1);
    const auto leaf = path.substr(slash == std::string::npos ? 0 : slash + 1);
    const Descriptor opened(shared_parent < 0 ? ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1);
    const int directory = shared_parent < 0 ? opened.get() : shared_parent;
    if (directory < 0 || leaf.empty()) throw std::runtime_error("cannot open object directory");
    const auto sync_parent = [&] {
        if (shared_parent < 0 && ::fsync(directory)) throw std::runtime_error("cannot sync object directory");
    };

    int fd = -1;
    std::string temporary;
    char link[64];
    if (policy == Publication::exclusive) {
        // An earlier writer may have died after linking but before syncing.
        struct stat st{};
        if (!::fstatat(directory, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW)) {
            if (!S_ISREG(st.st_mode)) throw std::runtime_error("existing object is not a regular file");
            sync_parent();
            return false;
        }
        if (errno != ENOENT) throw std::runtime_error("cannot inspect object");
        fd = ::openat(directory, ".", O_TMPFILE | O_WRONLY | O_CLOEXEC, 0600);
        if (fd >= 0) {
            std::snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
            if (::access(link, F_OK)) {
                ::close(fd);
                fd = -1;
            }
        } else if (errno != EOPNOTSUPP && errno != EINVAL && errno != EISDIR && errno != ENOSYS) {
            throw std::runtime_error("cannot stage a new object");
        }
    }
    if (fd < 0) {
        temporary = parent + "/.ghimera-object-XXXXXX";
        fd = ::mkostemp(temporary.data(), O_CLOEXEC);
        if (fd < 0) throw std::runtime_error("cannot stage a new object");
    }
    try {
        write_object(fd);
        if (::fchmod(fd, mode) != 0) throw std::runtime_error("cannot set staged object permissions");
        if (::fsync(fd) != 0) throw std::runtime_error("cannot sync staged object");
        bool created = true;
        if (temporary.empty()) {
            created = !::linkat(AT_FDCWD, link, directory, leaf.c_str(), AT_SYMLINK_FOLLOW);
            if (!created && errno != EEXIST) throw std::runtime_error("cannot link staged object");
        }
        const int status = ::close(fd);
        fd = -1;
        if (status != 0) throw std::runtime_error("cannot close staged object");
        if (policy == Publication::replace) {
            if (::rename(temporary.c_str(), path.c_str()) != 0) throw std::runtime_error("cannot replace staged object");
        } else if (!temporary.empty()) {
            created = install_new(temporary, path);
        }
        temporary.clear();
        sync_parent();
        return created;
    } catch (...) {
        if (fd >= 0) ::close(fd);
        if (!temporary.empty()) ::unlink(temporary.c_str());
        throw;
    }
}

}  // namespace

bool DurableLinks::stage(const std::string& path, const std::function<std::string()>& encode) {
    const auto slash = path.rfind('/');
    const auto parent = slash == std::string::npos ? "." : path.substr(0, slash);
    if (!directory_) {
        parent_ = parent;
        directory_.reset(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!directory_) throw std::runtime_error("cannot open original directory");
    }
    if (parent != parent_) throw std::logic_error("an original batch spans directories");
    return publish_object(path, 0600, Publication::exclusive, [&](int fd) { write_all(fd, encode()); }, directory_.get());
}

void DurableLinks::seal() {
    if (!directory_) return;
    struct stat held{}, named{};
    if (::fsync(directory_.get()) || ::fstat(directory_.get(), &held) || ::lstat(parent_.c_str(), &named) ||
        held.st_dev != named.st_dev || held.st_ino != named.st_ino)
        throw std::runtime_error("cannot confirm durable original directory");
    directory_.reset();
}

void write_file_atomic(const std::string& path, const std::string& data, unsigned mode) {
    publish_object(path, mode, Publication::replace, [&](int fd) { write_all(fd, data); });
}

bool create_exclusive(const std::string& path, const std::string& data, unsigned mode) {
    return publish_object(path, mode, Publication::exclusive, [&](int fd) { write_all(fd, data); });
}

bool create_exclusive(const std::string& path, std::FILE* data, uint64_t bytes, unsigned mode) {
    return publish_object(path, mode, Publication::exclusive, [&](int fd) {
        read_exact(data, bytes, [&](std::string_view part) { write_all(fd, part); });
    });
}

File anonymous_file(const std::string& directory) {
    std::string name = directory + "/.ghimera-body-XXXXXX";
    int fd = ::mkostemp(name.data(), O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("cannot create temporary acquisition file");
    if (::unlink(name.c_str()) != 0) {
        ::close(fd);
        throw std::runtime_error("cannot unlink temporary acquisition file");
    }
    File file(::fdopen(fd, "w+b"), std::fclose);
    if (!file) {
        ::close(fd);
        throw std::runtime_error("cannot open temporary acquisition file");
    }
    return file;
}

void seek_file(std::FILE* file, uint64_t offset) {
    std::clearerr(file);
    if (::fseeko(file, static_cast<off_t>(offset), SEEK_SET) != 0)
        throw std::runtime_error("cannot seek acquisition file");
}

void reset_file(std::FILE* file) {
    seek_file(file);
    if (::ftruncate(::fileno(file), 0) != 0) throw std::runtime_error("cannot truncate acquisition file");
}

std::string read_file_at(std::FILE* file, uint64_t offset, size_t count) {
    seek_file(file, offset);
    std::string part(count, '\0');
    part.resize(std::fread(part.data(), 1, count, file));
    if (std::ferror(file)) throw std::runtime_error("cannot read acquisition file");
    return part;
}

std::string stage_snapshot_file(const std::string& path, std::FILE* file, uint64_t bytes) {
    Sha256 sha;
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) throw std::runtime_error("cannot stage a new object");
    try {
        read_exact(file, bytes, [&](std::string_view part) {
            if (!sha.update(part)) throw std::runtime_error("SHA-256 update failed");
            write_all(fd, part);
        });
        if (::fchmod(fd, 0600) || ::fsync(fd)) throw std::runtime_error("cannot sync snapshot member");
    } catch (...) {
        ::close(fd);
        throw;
    }
    if (::close(fd)) throw std::runtime_error("cannot close snapshot member");
    return sha.finish();
}

std::string sha256_file(std::FILE* file, uint64_t bytes) {
    Sha256 sha;
    read_exact(file, bytes, [&](std::string_view part) {
        if (!sha.update(part)) throw std::runtime_error("SHA-256 update failed");
    });
    return sha.finish();
}

void make_dirs(const std::string& path, unsigned mode) {
    struct stat st{};
    if (!::stat(path.c_str(), &st) && S_ISDIR(st.st_mode)) return;
    std::string cur;
    for (const auto& part : split(path, '/')) {
        cur += part;
        if (!cur.empty() && ::mkdir(cur.c_str(), mode) != 0 && errno != EEXIST)
            throw std::runtime_error("cannot create directory " + cur + ": " + std::strerror(errno));
        cur += '/';
    }
}

bool path_exists(const std::string& path) {
    struct stat st;
    return ::stat(path.c_str(), &st) == 0;
}

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

}  // namespace ghn
