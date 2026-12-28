#pragma once

#include <functional>
#include <string>

#include "json.hpp"
#include "service_settings.hpp"
#include "recipe_policy.hpp"
#include "state.hpp"

namespace ghn {

struct CaptureOptions;

using Acquire = std::function<json::Value(const Spec&, const std::string& run_id, const std::string& private_collection,
                                          const std::function<bool()>& cancelled, const std::function<bool()>& interrupt_fetch,
                                          const std::function<double()>& request_time,
                                          int watch_request_max_items, const CaptureOptions& capture, const json::Value& observation_source)>;

void serve_control(State& state, const std::string& socket_path, const std::string& specs_directory,
                   const json::Value& capabilities, const std::function<bool(const Spec&)>& allowed,
                   const std::function<bool(const Spec&)>& watch_request_allowed,
                   const Acquire& acquire, const std::function<bool()>& stopping,
                   const std::function<void()>& refresh_capabilities, const ServiceSettings& settings = {});

}  // namespace ghn
