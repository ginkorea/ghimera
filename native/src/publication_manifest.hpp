#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn::publication {

// Error codes cross the command and service boundary. Keep paths and provider data private.
struct Refusal : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline void require(bool ok, const char* code) {
    if (!ok) throw Refusal(code);
}

bool digest(const std::string&);
bool identifier(const std::string&);
bool relative_key(const std::string&);
void unique_fields(const json::Value&);
std::string object_key(const std::string& sha256);
std::string completion_key(long long sequence);

inline constexpr long long max_manifest = 16LL << 20;
inline constexpr long long max_object = 1LL << 40;
inline constexpr long long max_line = 64LL << 20;
inline constexpr long long max_expanded = 1LL << 31;

struct Member {
    std::string role, name, sha256;
    long long bytes = 0;
    // Present on gzip originals. The transferred bytes have their own digest above.
    std::string original_sha256;
    long long original_bytes = 0;
    bool operator==(const Member&) const = default;
};

struct Approval {
    std::string id, sha256, expires_at;
    std::string originals;
    bool media = false, protected_data = false;
    bool operator==(const Approval&) const = default;
};

struct Manifest {
    std::string producer, destination, installation_sha256;
    std::string mode, source, subject, revision;
    Approval approval;
    std::string format;
    // For a metadata projection, the local feed is distinct from the transmitted object.
    std::string source_batch_sha256;
    long long records = 0;
    std::vector<Member> objects;

    // Sequence belongs to the destination stream. A retry always reuses it.
    long long sequence = 0;
    std::string previous_manifest_sha256;
    std::string owner() const;
    std::string id() const;
    std::string bytes() const;
    long long transferred() const;
    static Manifest parse(const std::string& bytes);
};

}  // namespace ghn::publication
