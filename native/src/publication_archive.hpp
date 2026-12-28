#pragma once

#include <chrono>
#include <stop_token>
#include "publication_codec.hpp"
#include "publication_queue.hpp"

namespace ghn::publication {

// A seal commits to an ordered contiguous interval of one approved v1 stream.
// Original objects and immutable completions remain at their v1 keys.
struct Seal {
    std::string encoding, producer, installation, destination, approval, format, sha256;
    long long first = 0, bytes = 0, expanded = 0, rows = 0;
    std::vector<std::string> manifests;

    std::string table_key() const;
    std::string wire() const;
    std::string id() const;
    static Seal parse(const std::string& wire, const std::string& trusted_digest);
    void check(const Ticket&, size_t index) const;
};

// A single allowance covers planning, member readback and commit, including splits.
struct ArchiveRun {
    const Policy& policy;
    std::stop_token stop;
    std::chrono::steady_clock::time_point deadline;
    long long remaining;
    ArchiveRun(const Policy& p, std::stop_token token);
    bool interrupted() const noexcept;
    void check() const;
    void charge(long long bytes);
};

long long receipt_size(const Ticket&);

struct Packed {
    Seal seal;
    std::string table;
};

std::string seal_key(const std::string& digest);
Packed pack_archive(ArchiveRun&, std::vector<Ticket>&, bool pending);
void confirm_archive(ArchiveRun&, const Seal&, const std::vector<Ticket>&);
json::Value read_archive(const std::filesystem::path& stream, const std::string& digest,
                         const std::filesystem::path& restore = {});
}  // namespace ghn::publication
