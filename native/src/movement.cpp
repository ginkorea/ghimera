#include "movement.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "util.hpp"

namespace ghn {
namespace {

double measured(const json::Value& row, const char* field) {
    const auto* value = row.find(field);
    if (!value || !value->is_number() || !std::isfinite(value->as_number()))
        throw std::invalid_argument("aircraft snapshot requires finite measurements");
    return value->as_number();
}

long long micros(double seconds) {
    if (!std::isfinite(seconds) || seconds < -62135596800.0 || seconds >= 253402300800.0)
        throw std::invalid_argument("movement time is out of range");
    const auto whole = std::floor(seconds);
    return static_cast<long long>(whole) * 1000000 + static_cast<long long>(std::nearbyint((seconds - whole) * 1000000));
}

}  // namespace

bool FirstAlertRecipe::Movement::Region::contains(double latitude, double longitude) const {
    const bool longitude_match = west <= east ? west <= longitude && longitude <= east : longitude >= west || longitude <= east;
    return south <= latitude && latitude <= north && longitude_match;
}

void MovementMemory::aircraft(const std::string& scope, const std::string& revision, const FirstAlertRecipe::Movement& policy,
                              const std::string& payload, double observed,
                              const std::function<bool(const std::vector<MovementAlert>&)>& publish) {
    derive(scope, revision, policy, observed, [&](const Observe& sample) {
        const auto document = json::parse(payload);
        const auto time = measured(document, "now");
        const auto snapshot_us = micros(time > 1e12 ? time / 1000.0 : time);
        const auto* aircraft = document.find("ac");
        if (!aircraft) aircraft = document.find("aircraft");
        if (!aircraft || !aircraft->is_array()) throw std::invalid_argument("expected an aircraft snapshot array");
        for (const auto& row : aircraft->as_array()) {
            if (!row.is_object()) throw std::invalid_argument("expected an aircraft snapshot row");
            const auto* lat = row.find("lat");
            const auto* lon = row.find("lon");
            const auto* age_field = row.find("seen_pos");
            if (!lat || lat->is_null() || !lon || lon->is_null() || !age_field || age_field->is_null()) continue;
            const auto age = measured(row, "seen_pos");
            if (age < 0 || age > policy.stale_seconds) continue;
            const auto squawk = row.str("squawk");
            sample(ascii_lower(row.str("hex")), snapshot_us - micros(age), measured(row, "lat"), measured(row, "lon"),
                   (squawk == "7500" || squawk == "7600" || squawk == "7700") ? "squawk_" + squawk : std::string{});
        }
    }, publish);
}

void MovementMemory::maritime(const std::string& scope, const std::string& revision, const FirstAlertRecipe::Movement& policy,
                              const json::Array& reports, double observed,
                              const std::function<bool(const std::vector<MovementAlert>&)>& publish) {
    derive(scope, revision, policy, observed, [&](const Observe& sample) {
        for (const auto& report : reports) {
            const auto mmsi = report.integer("mmsi", 0);
            if (mmsi < 100000000 || mmsi > 999999999) continue;
            const auto epoch = parse_instant(report.str("received"));
            if (!epoch) throw std::invalid_argument("maritime report requires a provider receive instant");
            sample(std::to_string(mmsi), micros(*epoch), measured(report, "latitude"), measured(report, "longitude"),
                   report.integer("status", -1) == 2 ? "not_under_command" : "");
        }
    }, publish);
}

void MovementMemory::derive(const std::string& scope, const std::string& revision, const FirstAlertRecipe::Movement& policy,
                            double observed, const std::function<void(const Observe&)>& decode,
                            const std::function<bool(const std::vector<MovementAlert>&)>& publish) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(scopes_, [observed](const auto& entry) { return entry.second.expires < observed; });
    const auto old = scopes_.find(scope);
    auto members = old != scopes_.end() && old->second.revision == revision ? old->second.members : Memberships{};
    std::vector<MovementAlert> alerts;
    const auto observed_us = micros(observed);
    const auto fresh = observed_us - micros(policy.stale_seconds);
    const auto present = observed_us - micros(policy.state_retention_seconds);
    std::erase_if(members, [present](const auto& entry) { return entry.second.sample_us < present; });
    decode([&](std::string entity, long long sample, double latitude, double longitude, std::string signal) {
        if (entity.empty() || (!policy.watchlist.empty() && !std::binary_search(policy.watchlist.begin(), policy.watchlist.end(), entity)) ||
            sample < fresh || sample > observed_us || std::abs(latitude) > 90 || std::abs(longitude) > 180) return;
        const auto previous = members.find(entity);
        if (previous != members.end() && sample <= previous->second.sample_us) return;
        if (previous == members.end() && members.size() >= policy.max_entities)
            throw std::invalid_argument("movement membership capacity reached");
        std::vector<size_t> matched;
        for (size_t i = 0; i < policy.regions.size(); ++i)
            if (policy.regions[i].contains(latitude, longitude)) matched.push_back(i);
        auto add = [&](const std::string& kind, size_t index) {
            const auto& region = policy.regions[index];
            alerts.push_back({entity, kind, region.name, region.country, sample});
        };
        if (previous == members.end()) {
            for (const auto index : matched) add("region_presence", index);
        } else {
            const auto& old = previous->second.regions;
            for (const auto index : matched)
                if (!std::binary_search(old.begin(), old.end(), index)) add("region_entry", index);
            for (const auto index : old)
                if (!std::binary_search(matched.begin(), matched.end(), index)) add("region_exit", index);
        }
        if (!signal.empty() && (previous == members.end() || signal != previous->second.signal))
            for (const auto index : matched) add(signal, index);
        members.insert_or_assign(std::move(entity), Member{sample, std::move(matched), std::move(signal)});
    });
    if (publish(alerts)) scopes_.insert_or_assign(scope, Scope{revision, observed + policy.state_retention_seconds, std::move(members)});
}

}  // namespace ghn
