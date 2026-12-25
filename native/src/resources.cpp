#include "resources.hpp"

#include <algorithm>
#include <map>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "strict.hpp"
#include "util.hpp"

namespace ghn {
namespace {
using json::Value;
constexpr const char* optional_limits[] = {"max_delivery_backlog", "max_process_rss_bytes", "min_temp_free_bytes"};
Value read_limits(const Value& value) {
    strict::Model m(value, "service.resources");
    const auto total = m.integer("max_active", 16, 1, 128);
    for (auto key : {"max_standing", "max_mission", "max_research", "max_per_host", "max_per_source", "max_per_profile"})
        m.integer(key, total, 1, 128);
    const auto research = m.integer("reserved_research", 0, 0, total - 1);
    m.integer("reserved_collection", 0, 0, total - research);
    if (m.out().integer("reserved_collection") >= total)
        strict::refuse("service.resources.reserved_collection", "must leave room for research");
    for (const auto* name : optional_limits) if (m.get(name)) m.integer(name, 1, 1);
    m.integer("min_free_bytes", 0, 0);
    m.integer("standing_priority_seconds", 0, -3600, 3600);
    m.finish();
    return m.out();
}

long long available(const std::string& directory) {
    std::error_code ec;
    const auto info = std::filesystem::space(directory, ec);
    return ec ? -1 : static_cast<long long>(info.available);
}

long long resident_bytes() {
    long long pages = 0, resident = 0;
    const auto size = ::sysconf(_SC_PAGESIZE);
    if (size <= 0 || !(std::ifstream("/proc/self/statm") >> pages >> resident)) return -1;
    return resident * size;
}

std::string pressure_at(const Value& limits, const std::string& directory, Value* status = nullptr) {
    const auto minimum = limits.integer("min_free_bytes");
    const auto free = (minimum || status) ? available(directory) : 0;
    const bool disk = minimum && free < minimum;
    if (status) {
        status->set("available_bytes", free);
        status->set("storage_pressure", disk);
    }
    bool temp = false, memory = false;
    if (limits.has("min_temp_free_bytes") || status) {
        std::error_code error;
        const auto path = std::filesystem::temp_directory_path(error);
        const auto space = error ? -1 : available(path.string());
        temp = limits.has("min_temp_free_bytes") && space < limits.integer("min_temp_free_bytes");
        if (status) status->set("temp_available_bytes", space);
    }
    if (limits.has("max_process_rss_bytes") || status) {
        const auto rss = resident_bytes();
        memory = limits.has("max_process_rss_bytes") && (rss < 0 || rss >= limits.integer("max_process_rss_bytes"));
        if (status) status->set("process_rss_bytes", rss);
    }
    if (disk) return "storage_pressure";
    if (temp) return "temporary_storage_pressure";
    if (memory) return "memory_pressure";
    return {};
}

void validate(const Value& limits, const Value& cap) {
    for (const auto* key : optional_limits)
        if (limits.has(key) != cap.has(key))
            strict::refuse(std::string("service.resources.") + key, "must remain present when installed");
    for (const auto& [name, value] : cap.members()) {
        const bool minimum = name.starts_with("min_") || name.starts_with("reserved_");
        if (name != "standing_priority_seconds" &&
            (minimum ? limits.integer(name) < cap.integer(name) : limits.integer(name) > cap.integer(name)))
            strict::refuse("service.resources." + name, "is outside the installed limits");
    }
}
}  // namespace

Resources::Resources(const Value& table) : ceiling_(read_limits(table)), limits_(ceiling_) {}

void Resources::start(std::string directory, const Value& saved) {
    std::lock_guard lock(mutex_);
    if (!saved.is_null()) {
        auto limits = read_limits(saved);
        for (const auto* key : optional_limits)
            if (ceiling_.has(key) && !limits.has(key)) limits.set(key, *ceiling_.find(key));
        validate(limits, ceiling_);
        limits_ = std::move(limits);
    }
    directory_ = std::move(directory);
}

void Resources::update(const Value& value, const std::function<void(const std::string&)>& save) {
    auto next = read_limits(value);
    validate(next, ceiling_);
    std::lock_guard lock(mutex_);
    save(json::dump(next));
    limits_ = std::move(next);
}

long long Resources::delivery_limit() const {
    std::lock_guard lock(mutex_);
    return limits_.integer("max_delivery_backlog");
}

std::string Resources::pressure_reason() const {
    std::lock_guard lock(mutex_);
    return pressure_at(limits_, directory_);
}

double Resources::priority(bool standing) const {
    std::lock_guard lock(mutex_);
    return standing ? limits_.integer("standing_priority_seconds") : 0;
}

std::string Resources::capacity(const Demand& d) {
    if (directory_.empty()) return "starting";
    if (auto reason = pressure_at(limits_, directory_); !reason.empty()) return reason;
    int total = 0, research = 0, same = 0, source = 0, profile = 0, any = 0;
    std::map<std::string, int> hosts;
    std::erase_if(active_, [](const auto& w) { return w.expired(); });
    for (const auto& weak : active_) if (auto item = weak.lock()) {
        ++total;
        research += item->workload == "research";
        same += item->workload == d.workload;
        source += d.source == item->source;
        profile += d.profile == item->profile;
        any += item->hosts.empty();
        for (const auto& host : item->hosts) ++hosts[host];
    }
    const auto maximum = limits_.integer("max_active");
    if (total >= maximum) return "global_capacity";
    if (d.workload == "research" ? research >= maximum - limits_.integer("reserved_collection")
                                 : total - research >= maximum - limits_.integer("reserved_research"))
        return "reserved_capacity";
    if (same >= limits_.integer("max_" + d.workload)) return "workload_capacity";
    if (source >= limits_.integer("max_per_source")) return "source_capacity";
    if (profile >= limits_.integer("max_per_profile")) return "profile_capacity";
    const auto cap = limits_.integer("max_per_host");
    if (any >= cap) return "host_capacity";
    for (const auto& [host, count] : hosts)
        if (any + count >= cap && (d.hosts.empty() || d.hosts.contains(host))) return "host_capacity";
    return {};
}

// Give the other scheduler first refusal of the next shared slot. Expire
// cancelled requests, and never wait on a pool that cannot use the slot.
std::string Resources::reason(const Demand& d, bool waiting) {
    const int pool = d.workload == "research";
    auto why = capacity(d);
    const auto now = Clock::now();
    const auto& other = waiting_[1 - pool];
    if (why.empty() && last_ == pool && other && other->until > now && capacity(other->demand).empty())
        why = "scheduler_turn";
    if (waiting && (why == "global_capacity" || why == "host_capacity" || why == "source_capacity" ||
                    why == "profile_capacity" || why == "scheduler_turn"))
        waiting_[pool] = Waiting{d, now + std::chrono::seconds(2)};
    return why;
}

std::string Resources::check(const Demand& d, bool waiting) {
    std::lock_guard lock(mutex_);
    return reason(d, waiting);
}

Permit Resources::acquire(Demand d) {
    std::lock_guard lock(mutex_);
    auto why = reason(d, true);
    if (d.workload == "research") research_wait_ = why;
    if (!why.empty()) return {};
    last_ = d.workload == "research";
    waiting_[last_].reset();
    auto ticket = std::make_shared<const Demand>(std::move(d));
    active_.push_back(ticket);
    return ticket;
}

Value Resources::status() {
    std::lock_guard lock(mutex_);
    auto report = Value::object();
    report.set("limits", limits_);
    report.set("ceiling", ceiling_);
    report.set("revision", sha256_hex(canonical_bytes(limits_)));
    report.set("pressure_reason", pressure_at(limits_, directory_, &report));
    report.set("research_wait", waiting_[1] && waiting_[1]->until > Clock::now() ? research_wait_ : "");
    report.set("active", static_cast<int>(std::count_if(active_.begin(), active_.end(), [](const auto& w) { return !w.expired(); })));
    return report;
}
}  // namespace ghn
