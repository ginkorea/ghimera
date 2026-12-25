#pragma once
#include <functional>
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
    bool pressure() const;
    std::string check(const Demand& demand);
    Permit acquire(Demand demand);
    json::Value status();
    double priority(bool standing) const;
private:
    std::string reason(const Demand& demand);
    mutable std::mutex mutex_;
    json::Value ceiling_, limits_;
    std::string directory_;
    std::vector<std::weak_ptr<const Demand>> active_;
    std::string research_wait_;
};
}  // namespace ghn
