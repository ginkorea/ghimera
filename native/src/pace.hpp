// A fast human pace, shared by every watch in the process (port of ghimera.watch_pace, with the
// collector kit's fixes): one request at a time per host; a jittered gap after each request to
// the same host; a rolling hourly cap kept in the state; throttle cooldowns honoring a longer
// Retry-After, persisted (they survive a restart); a global bound on simultaneous requests.
// Kit fix: a host whose wait is longer than max_wait refuses at once ("deferred") instead of
// holding a worker asleep for half an hour.
#pragma once
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>

#include "spec.hpp"
#include "state.hpp"

namespace ghn {

class HostUnavailable : public std::runtime_error {
public:
    HostUnavailable(const std::string& host, std::string reason)
        : std::runtime_error(host + ": " + reason), reason_(std::move(reason)) {}
    const std::string& reason() const { return reason_; }

private:
    std::string reason_;
};

// Retry-After as delta seconds or an HTTP date; negative when malformed.
double retry_after_seconds(const std::string& value, double now);

class Pacer {
public:
    using Clock = std::function<double()>;
    using Sleep = std::function<void(double)>;

    Pacer(State& state, int global_concurrency = 6, Clock clock = nullptr, Sleep sleep = nullptr,
          uint64_t seed = 0, double max_wait = 300.0);

    std::string available(const std::string& host);

    class Slot {
    public:
        Slot(Pacer& p, const std::string& host, const Pace& pace);
        ~Slot();
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;

    private:
        Pacer& p_;
        std::string host_;
        Pace pace_;
        std::unique_lock<std::mutex> host_lock_;
    };

    double throttled(const std::string& host, const Pace& pace, int attempt, const std::string& retry_after);
    void blocked(const std::string& host, const Pace& pace, const std::string& reason, int status);
    double now() const { return clock_(); }

private:
    std::mutex& host_mutex(const std::string& host);
    void acquire_global();
    void release_global();

    State& state_;
    Clock clock_;
    Sleep sleep_;
    std::mt19937_64 rng_;
    std::mutex rng_mu_;
    double max_wait_;
    std::mutex map_mu_;
    std::map<std::string, std::unique_ptr<std::mutex>> host_locks_;
    std::map<std::string, double> next_;
    std::mutex global_mu_;
    std::condition_variable global_cv_;
    int global_free_;
};

}  // namespace ghn
