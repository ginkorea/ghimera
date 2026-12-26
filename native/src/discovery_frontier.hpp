#pragma once

#include <functional>
#include <set>
#include <span>
#include <vector>

#include "coverage.hpp"
#include "spec.hpp"
#include "state.hpp"

namespace ghn {

void queue_discoveries(State&, const Spec&, const Site&, std::span<const State::PublisherLead>, double now,
                       const std::string& parent, const std::string& digest, const std::string& reader);
void restore_origin(State&, const Spec&, const Site&, const std::string& url, Coverage&);
void finish_discovery(State&, const Spec&, const Site&, const std::string& url);

// Spend the item budget on both this poll's links and outstanding older leads.
std::vector<State::PublisherLead> discovery_order(State&, const Spec&, const Site&,
                                                  std::vector<State::PublisherLead> current, int limit);

struct DiscoveryPage {
    const Seed* seed;
    std::string url;
    bool backfill;
    std::string next_seed = {};
    int depth = 0;
    double added = 0;
    std::string parent = {}, digest = {}, ancestry = {};
};

// Rebuild roots from the approved site every round. Only pending continuations
// and the last served root need to survive a restart.
class DiscoveryFrontier {
public:
    DiscoveryFrontier(State&, const Spec&, const Site&, Coverage&, double now, std::vector<DiscoveryPage>& roots);
    void served(const DiscoveryPage&);
    void follow(const DiscoveryPage&, const std::string& target, const std::string& digest,
                std::vector<DiscoveryPage>& queue);
    std::function<void()> checkpoint(const std::vector<DiscoveryPage>& queue);

private:
    State& state_;
    const Site& site_;
    Coverage& coverage_;
    std::string scope_, revision_, last_;
    long long round_ = 0;
    double now_;
    std::set<std::string> queued_;
};

}  // namespace ghn
