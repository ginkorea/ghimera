#pragma once
#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {
struct Demand {
    std::string workload, source, profile;
    std::set<std::string> hosts;  // empty means potentially any host
};
using Permit = std::shared_ptr<const Demand>;

// One ledger for both scheduling loops. A permit lives through the last worker join.
class Resources {
public:
    explicit Resources(const json::Value& table);
    json::Value ceiling() const { return ceiling_; }
    void start(std::string directory, const json::Value& saved);
    void update(const json::Value& limits, const std::function<void(const std::string&)>& save);
    std::string pressure_reason() const;
    bool pressure() const { return !pressure_reason().empty(); }
    long long delivery_limit() const;
    std::string check(const Demand& demand, bool waiting = false);
    Permit acquire(Demand demand);
    json::Value status();
    double priority(bool standing) const;
private:
    std::string capacity(const Demand& demand, const Demand* contender = nullptr);
    std::string reason(const Demand& demand, bool waiting);
    using Clock = std::chrono::steady_clock;
    struct Waiting {
        Demand demand;
        Clock::time_point until;
    };
    std::array<std::optional<Waiting>, 2> waiting_;
    int last_ = -1;
    mutable std::mutex mutex_;
    json::Value ceiling_, limits_;
    std::string directory_;
    std::vector<std::weak_ptr<const Demand>> active_;
    std::string research_wait_;
};
}  // namespace ghn
