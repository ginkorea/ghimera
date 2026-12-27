#include "service_settings.hpp"

#include "util.hpp"

namespace ghn {

std::string ServiceSettings::policy_sha256() const {
    auto held = options;
    held.erase("version");  // an upgrade is not a change of settings
    return sha256_hex(canonical_bytes(held));
}

ServiceSettings read_service_settings(const json::Value& raw) {
    strict::Model m(raw, "service");
    ServiceSettings s;
    m.literal("schema", "", {"ghimera.native-service/1"}, true);
    if (const auto* table = m.get("resources")) {
        s.resources = std::make_shared<Resources>(*table);
        m.put("resources", s.resources->ceiling());
    }
    // Socket-only sites can use the scheduler without opening a TCP port.
    const bool local = m.get("unix_only") && m.boolean("unix_only", false);
    if (!local) s.listener = read_listener(m);
    if (const auto* store = m.get("delivery_destination")) {
        if (local) strict::refuse("service.delivery_destination", "requires the HTTP listener");
        s.delivery_destination = read_directory_delivery(*store, "service.delivery_destination");
        m.put("delivery_destination", s.delivery_destination->canonical);
    }
    if (const auto* table = m.get("jobs")) {
        strict::Model jobs(*table, "service.jobs");
        s.max_jobs = jobs.integer("max_jobs", 1000, 1, 1'000'000);
        s.max_active_jobs = static_cast<int>(jobs.integer("max_active_jobs", 1, 1, 16));
        s.shutdown_grace_seconds = jobs.flt("shutdown_grace_seconds", 30, 0, true, 86400);
        if (jobs.get("max_queued")) s.max_queued = jobs.integer("max_queued", 0, 1, 1000000);
        if (jobs.get("reserved_watch_queue")) {
            s.reserved_watch_queue = jobs.integer("reserved_watch_queue", 0, 0, 999999);
            if (s.reserved_watch_queue && s.reserved_watch_queue >= s.max_queued)
                strict::refuse("service.jobs.reserved_watch_queue", "requires max_queued and at least one unreserved slot");
        }
        for (auto [name, value] : {std::pair{"max_active_collections", &s.max_active_collections},
                                  {"max_active_per_source", &s.max_active_per_source},
                                  {"max_active_per_profile", &s.max_active_per_profile}})
            if (jobs.get(name)) *value = jobs.integer(name, 0, 1, 64);
        jobs.finish();
        if (s.max_active_jobs > s.max_jobs) strict::refuse("service.jobs.max_active_jobs", "is above max_jobs");
        m.put("jobs", jobs.out());
    }
    if (const auto* table = m.get("recovery")) {
        strict::Model recovery(*table, "service.recovery");
        s.recovery.emplace();
        s.recovery->hold = recovery.literal("on_restart", "", {"hold", "continue"}, true) == "hold";
        s.recovery->max_attempts = recovery.integer("max_attempts", 3, 1, 1000);
        recovery.finish();
        m.put("recovery", recovery.out());
    }
    if (const auto* table = m.get("research")) {
        if (!s.listener) strict::refuse("service.research", "is reached through the port, which needs its own settings");
        s.research = *table;
        m.put("research", *table);
        s.research_source = m.str("research_source", "web_news");
    }
    m.finish();
    s.canonical = m.out();
    return s;
}

}  // namespace ghn
