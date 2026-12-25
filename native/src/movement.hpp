#pragma once

#include <functional>
#include <mutex>

#include "spec.hpp"

namespace ghn {

struct MovementAlert {
    std::string entity, kind, region, country;
    long long sample_us = 0;
};

// Coordinate-free, process-local baselines scoped to a watch or private mission.
class MovementMemory {
public:
    void aircraft(const std::string& scope, const std::string& revision, const FirstAlertRecipe::Movement& policy,
                  const std::string& payload, double observed,
                  const std::function<bool(const std::vector<MovementAlert>&)>& publish);
    void maritime(const std::string& scope, const std::string& revision, const FirstAlertRecipe::Movement& policy,
                  const json::Array& reports, double observed,
                  const std::function<bool(const std::vector<MovementAlert>&)>& publish);

private:
    struct Member {
        long long sample_us;
        std::vector<size_t> regions;
        std::string signal;
    };
    using Memberships = std::map<std::string, Member>;
    struct Scope {
        std::string revision;
        double expires;
        Memberships members;
    };
    using Observe = std::function<void(std::string, long long, double, double, std::string)>;
    void derive(const std::string& scope, const std::string& revision, const FirstAlertRecipe::Movement& policy,
                double observed, const std::function<void(const Observe&)>& decode,
                const std::function<bool(const std::vector<MovementAlert>&)>& publish);
    std::mutex mutex_;
    std::map<std::string, Scope> scopes_;
};

}  // namespace ghn
