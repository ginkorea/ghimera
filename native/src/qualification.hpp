#pragma once

#include <time.h>

#include <atomic>
#include <filesystem>
#include <iosfwd>
#include <map>
#include <stdexcept>
#include <string_view>

#include "publication_policy.hpp"

namespace ghn::qualification {
namespace fs = std::filesystem;
using json::Value;

// Only fixed reason codes may cross the reporting boundary.
struct Refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};
inline void check(bool test, const char* reason) {
    if (!test) throw Refused(reason);
}
const Value& field(const Value&, std::string_view);
long long counter(const Value&, const std::string&);
std::string hash(const Value&);
std::string file_digest(const fs::path&, long long limit);
long long milliseconds(clockid_t clock);

struct Profile {
    fs::path file, package, artifact, socket, bundle;
    std::vector<fs::path> inputs;
    std::map<std::string, fs::path> receivers, sensors;
    publication::Policy policy;
    std::string kind;
    long long publisher_pid, seconds, interval, gap, drain, period, free_bytes, free_inodes;
    std::map<std::string, long long> minimum;
    Value pin;
    static Profile load(const fs::path& file);
    Value binaries() const;
    std::string input_digest() const;
    Value limits() const;
};

inline constexpr long long max_log_bytes = 256LL << 20;
inline constexpr long long max_sample_bytes = 128LL << 10;

struct Observation {
    Value identity, sample;
};
Value recorder_cost();
Observation observe(const Profile&);
Value capture(const Profile&, const fs::path& log, const std::string& expected, const std::atomic<bool>& stop);
Value verify(const Profile&, const fs::path& log, const std::string& expected, const std::string& log_sha);
int command(const std::vector<std::string>&, const std::atomic<bool>& stop, std::ostream&);

}  // namespace ghn::qualification
