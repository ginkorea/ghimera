#pragma once

#include <thread>
#include "publication_catalog.hpp"

namespace ghn::publication {

// One independent maintenance worker per publisher. A grant can consume
// at most one bounded batch of each operation in a pass.
class Maintenance {
public:
    Maintenance(const Policy& policy, State& state) : policy_(policy), catalog_(state) {}
    bool enabled() const;
    void serve();
    void drain(std::stop_token stop = {});
    json::Value finish();

private:
    void advance(const Manifest&, bool retiring, std::stop_token);
    const Policy& policy_;
    Catalog catalog_;
    std::map<std::pair<std::string, bool>, long long> after_;
    long long packed_ = 0, removed_ = 0, errors_ = 0;
    std::jthread thread_;
};
}  // namespace ghn::publication
