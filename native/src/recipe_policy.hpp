#pragma once

#include "spec.hpp"

namespace ghn {
class Decisions;
struct MissionLeadScope {
    const Site* site;
    const char* refusal;
};

MissionLeadScope mission_lead_scope(const Spec& spec, const std::string& site_id, const std::string& url, bool capture);

// Whether a watch that was read under `before` may go on under `after`: its place in each site is kept by them.
bool standing_revision_allowed(const Spec& before, const Spec& after);

const char* recipe_capability_refusal(const Spec& spec, const json::Value& capabilities, bool mission);

struct RecipeRouteChecks {
    json::Value seed_refusals = json::Value::array();
    json::Value credential_refusals = json::Value::array();

    bool ready() const { return seed_refusals.size() == 0 && credential_refusals.size() == 0; }
};

RecipeRouteChecks check_recipe_routes(const Spec&, const Decisions&);
json::Array available_seed_kinds(const json::Value& capabilities);
const char* original_storage_refusal(const Spec&, bool raw_store);
bool recipe_needs_worker(const Spec&, const json::Value& capabilities);
bool native_stream_watch(const Spec&);
bool single_site_http(const Spec&);
bool standing_http_batch(const Spec&);
void limit_response_capture(Spec&, long long max_bytes, double seconds);
void limit_mission_sites(Spec&, const std::string& id, const json::Value* leads);
}  // namespace ghn
