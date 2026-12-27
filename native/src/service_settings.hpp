// What the api command takes from --service FILE (ghimera.native-service/1): the token-protected HTTP
// listener, limits on missions, and what happens to a mission that a crash cut off. Without the file
// the api answers on its Unix socket alone, missions have no limit in number and one runs at a time.
#pragma once
#include <memory>
#include <optional>
#include <string>

#include "delivery.hpp"
#include "resources.hpp"
#include "private_api.hpp"

namespace ghn {

namespace research { class RunService; }
namespace publication { struct Policy; }

struct RecoveryRule {
    bool hold = true;  // or carry on by itself, while attempts are left
    long long max_attempts = 3;
};

struct ServiceSettings {
    std::optional<ListenerConfig> listener;
    std::optional<DirectoryDeliveryConfig> delivery_destination;  // where PUT /deliveries/<id> keeps results
    long long max_jobs = 0;                                       // 0: no limit
    int max_active_jobs = 1;
    long long max_queued = 0, max_active_collections = 0, max_active_per_source = 0, max_active_per_profile = 0;
    long long reserved_watch_queue = 0;
    std::optional<double> shutdown_grace_seconds;  // absent: a stop waits for missions to finish
    std::optional<RecoveryRule> recovery;
    json::Value research;                          // [research], a ghimera.collection-service table, or null
    std::string research_source = "web_news";      // the record source under which its pages are read
    std::shared_ptr<research::RunService> runs;    // made from it by the api command
    json::Value canonical = json::Value::object();

    json::Value options = json::Value::object();  // the program's options in force, no secret among them
    std::string state_directory;
    std::shared_ptr<Resources> resources;
    std::function<json::Value()> delivery_status;
    const publication::Policy* publication = nullptr;
    // What a cut-off mission must find unchanged to go on. The limits here are not part of it, so raising
    // max_attempts lets a person take up a mission that used up its attempts.
    std::string policy_sha256() const;
};

ServiceSettings read_service_settings(const json::Value& raw);

}  // namespace ghn
