#pragma once

#include <map>
#include <optional>
#include <set>

#include "publication_evidence.hpp"

namespace ghn::publication {

struct Destination {
    std::string id, prefix;
    std::string directory, bucket, region, endpoint;
    std::string fingerprint() const;
    std::string stream(const std::string& producer) const;
};

struct QueueSize {
    long long deliveries = 0, bytes = 0;
    bool full(QueueSize limit, long long extra_bytes = 0, long long in_flight = 0) const;
};

struct Limits {
    long long deliveries, bytes, retry_seconds, poll_seconds;
    long long directory_workers = 1;
    bool wake_on_write = false;
    std::map<std::string, QueueSize> destinations;
    QueueSize capacity(const std::string& destination) const;
};

struct Retention {
    long long min_age_seconds = 604800, max_entries = 64, max_bytes = 64LL << 20;
    bool operator==(const Retention&) const = default;
};

struct Retirement {
    std::set<std::string> grants, holds;
    long long min_age_seconds, max_scan_files, max_scan_bytes;
    bool automatic;
    bool operator==(const Retirement&) const = default;
};

struct ArchivePolicy {
    std::optional<Retirement> retire;
    std::string encoding, input;
    std::set<std::string> grants;
    long long max_entries, max_rows, max_file_bytes, max_read_bytes, flush_seconds, max_seconds;
    bool automatic;
    json::Value review() const;
    bool operator==(const ArchivePolicy&) const = default;
};

struct Volume {
    std::string id;
    std::map<std::string, std::filesystem::path> roots;
    long long max_bytes, max_files, min_free_bytes, min_free_inodes, workspace_bytes, reserve_bytes, reserve_files,
        max_scan_entries;
    json::Value review() const;
    json::Value inspect() const;
    bool applies(const std::string& mode) const;
};

struct Policy {
    std::vector<Volume> volumes;
    void configure_volumes(const json::Value&);
    json::Value usage() const;
    std::string pressure(const std::string& mode) const;
    std::filesystem::path path, state, out, originals, research;
    std::string producer;
    Limits limits{};
    std::optional<Retention> retention;
    std::optional<ArchivePolicy> archive;
    std::map<std::string, Destination> destinations;
    std::vector<Manifest> grants;

    static Policy load(const std::filesystem::path& file);
    // All roots are operator-provisioned. A missing mount must never cause a new store.
    json::Value prepare() const;
    json::Value review() const;
    void approve(const std::string& review_sha256) const;
    std::string installation() const;
    void check_storage() const;
    void check_active() const;
    std::string approval_digest() const;
    void check_research(bool read_only = false) const;
    std::optional<Manifest> select(const std::string& mode, const std::string& source, const std::string& subject,
                                   const std::string& revision) const;
    const Destination& authorize(const Manifest&) const;
    void authorize_archive(const Manifest&) const;
    Locate local(const Manifest&) const;

private:
    std::string source_hash_;
};
}  // namespace ghn::publication
