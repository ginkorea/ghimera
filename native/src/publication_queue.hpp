#pragma once

#include "publication_policy.hpp"

namespace ghn {
class State;
}

namespace ghn::publication {

struct Ticket {
    Manifest manifest;
    std::string id, wire, status;
    long long attempts = 0;
    double verified_at = 0, published_at = 0;
};

struct Copy {
    std::string delivery, status, sha256;
    long long sequence = 0;
    bool shared = false;
};

struct Backlog {
    long long deliveries = 0, bytes = 0;
    std::map<std::string, QueueSize> destinations;
    QueueSize usage(const std::string& destination = {}) const;
    void add(const std::string& destination, long long size = 0, long long count = 1);
    bool full(const Limits& limits, const std::string& destination = {}, long long extra_bytes = 0) const;
    bool near_capacity(const Limits& limits, long long in_flight = 0) const;
};

// Same SQLite connection as the local outbox. Admission and local settlement
// commit together. Network operations must run outside these transactions.
class Ledger {
public:
    explicit Ledger(State& state) : state_(state) {}
    void install(const Policy&);
    void check(const Policy&) const;
    bool installed() const;
    void audit(const std::filesystem::path& root, bool bundled, json::Value& report) const;
    bool legacy_watch() const;
    std::map<std::string, long long> pending_runs() const;
    // Include destination totals when the policy contains smaller limits.
    Backlog pending(const Limits& limits = {}) const;
    bool full(const Limits& limits, const std::string& destination, long long extra_bytes = 0) const;
    std::string enqueue(Manifest manifest, const Policy&);
    json::Value status(const Limits&) const;
    json::Value checkpoints() const;
    static bool pauses_destination(const std::string& reason);
    std::vector<std::string> due(int limit) const;
    Ticket ticket(const std::string& id) const;
    void each(const std::function<void(const Ticket&)>& visit, const std::string& source = {}) const;
    std::map<std::string, long long> local_queues() const;
    bool open_feed(const std::string& source) const;
    std::vector<Copy> copies(const std::string& destination, long long after, long long count) const;
    void mark_copy(const std::string& id, bool complete);
    void begin(const Ticket&);
    void published(const Ticket&);
    void verified(const Ticket&);
    void defer(const Ticket&, const std::string& reason, double retry_at = 0);

private:
    State& state_;
};

}  // namespace ghn::publication
