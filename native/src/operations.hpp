#pragma once
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "state.hpp"

namespace ghn::ops {
// Retained private evidence is immutable between acquisitions. Only the
// active set needs per-collection memory, even after millions of retirements.
class MissionBytes {
public:
    explicit MissionBytes(std::string directory) : directory_(std::move(directory)) {}
    long long read();

    class Writer {
    public:
        Writer(MissionBytes& owner, std::string id);
        ~Writer();
        Writer(const Writer&) = delete;
        Writer& operator=(const Writer&) = delete;

    private:
        MissionBytes& owner_;
        std::string id_;
    };

private:
    void adjust(const std::string& id, bool starting);
    std::string directory_;
    std::mutex mutex_;
    std::set<std::string> active_;
    std::optional<long long> settled_;
    std::optional<std::pair<uintmax_t, uintmax_t>> volume_;
};

// Process-local counters only advance after a run receipt commits.
struct RunActivity {
    long long completed = 0, failed = 0, cancelled = 0, extraction_failures = 0;
    long long latest_observation_ms = 0, max_queue_ms = 0;
    void observe(const json::Value& record, const json::Value& receipt);
    json::Value report() const;
};

json::Value resources();
json::Value alerts(const json::Value& report);
json::Value inspect(State&, const json::Value& collection);
json::Value compact(State&, const json::Value& collection, const std::string& after, long long keep, bool apply);
bool pack_receipt(json::Value& run, std::string* original = nullptr);
void restore(json::Value& run);
}  // namespace ghn::ops
