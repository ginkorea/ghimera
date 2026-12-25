#pragma once

#include <functional>
#include <string>

#include "json.hpp"
#include "service_settings.hpp"
#include "spec.hpp"
#include "state.hpp"

namespace ghn {

struct CaptureOptions;

struct MissionLeadScope {
    const Site* site;
    const char* refusal;
};

MissionLeadScope mission_lead_scope(const Spec& spec, const std::string& site_id, const std::string& url, bool capture);

using Acquire = std::function<json::Value(const Spec&, const std::string& run_id, const std::string& private_collection,
                                          const std::function<bool()>& cancelled, const std::function<bool()>& interrupt_fetch,
                                          const std::function<double()>& request_time,
                                          int watch_request_max_items, const CaptureOptions& capture, const json::Value& observation_source)>;

// Whether a watch that was read under `before` may go on under `after`: its place in each site is kept by them.
bool standing_revision_allowed(const Spec& before, const Spec& after);

const char* recipe_capability_refusal(const Spec& spec, const json::Value& capabilities, bool mission);

void serve_control(State& state, const std::string& socket_path, const std::string& specs_directory,
                   const json::Value& capabilities, const std::function<bool(const Spec&)>& allowed,
                   const std::function<bool(const Spec&)>& watch_request_allowed,
                   const Acquire& acquire, const std::function<bool()>& stopping,
                   const std::function<void()>& refresh_capabilities, const ServiceSettings& settings = {});

}  // namespace ghn
