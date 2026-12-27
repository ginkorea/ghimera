#include "triggers.hpp"

#include "record_json.hpp"
#include "strict.hpp"

namespace ghn::profiles {
namespace {
using ai::fields;

Value load(State& state, const std::string& kind, const std::string& id) {
    const auto got = state.control_get(kind, id);
    return got ? json::parse(*got) : Value::object();
}

void put(State& state, const std::string& kind, const std::string& id, const Value& value) {
    state.control_set(kind, id, json::dump(value));
}

std::string refusal(State& state, const std::string& target, const Value& rule, double now) {
    if (!rule.find("enabled")->as_bool()) return "disabled";
    if (rule.str("approval") != rule.str("required_approval")) return "unapproved";
    if (now >= rule.integer("expires_at")) return "expired";
    if (state.control_get("trigger-pause", target)) return "paused";
    return "";
}

std::string check(State& state, const Value& rules, const Value& event, double now) {
    if (!event.str("refusal").empty()) return event.str("refusal");
    const auto target = event.str("target");
    const auto* rule = rules.find(target);
    if (!rule || rule->str("required_approval") != event.str("authorization")) return "approval_changed";
    if (rule->str("source_spec") != event.str("spec_sha256") || rule->str("site") != event.str("site") || rule->str("watch") != event.str("watch") ||
        rule->str("change") != event.str("change") || rule->str("source_revision") != event.str("source_revision"))
        return "out_of_scope";
    const auto source = load(state, "collections", event.str("collection_id"));
    if (source.str("mode") != "standing" || source.str("profile_revision") != event.str("source_revision") ||
        source.str("profile") != event.str("watch") || source.str("revision") != event.str("revision"))
        return "out_of_scope";
    return refusal(state, target, *rule, now);
}

// Forgetting a finished mission removes the collection and its runs in the
// same transaction that saves the action response. Old installations have
// that receipt too. A missing job alone cannot release an approved slot.
bool forgotten_mission(State& state, const std::string& target, const std::string& job) {
    const auto origin = state.control_get("trigger-job", job);
    if (!origin) return false;
    const auto event = load(state, "trigger-events", *origin);
    if (event.str("state") != "launched" || event.str("mode") != "mission" || event.str("id") != *origin ||
        event.str("job_id") != job || event.str("target") != target || event.str("authorization").empty()) return false;

    constexpr int page_size = 32;
    std::string after;
    for (;;) {
        const auto page = state.control_list("idempotency:action:" + job, after, page_size);
        for (const auto& [key, bytes] : page) {
            const auto saved = json::parse(bytes);
            const auto* receipt = saved.find("response");
            if (!receipt || receipt->str("state") != "forgotten") continue;
            const auto* trigger = receipt->find("trigger");
            const auto action = fields({{"action", "forget"}, {"idempotency_key", key}});
            return saved.str("request_sha256") == sha256_hex(canonical_bytes(action)) &&
                   receipt->str("id") == job && receipt->str("mode") == "mission" &&
                   receipt->str("profile") == target && receipt->str("profile_revision") == event.str("profile_revision") &&
                   receipt->str("authorization") == event.str("authorization") && trigger &&
                   trigger->str("event_id") == *origin && trigger->str("authorization") == event.str("authorization");
        }
        if (page.size() < page_size) return false;
        after = page.back().first;
    }
}

void settle(State& state, const Value& rules, Value event, double now, const Inspect& inspect, const Launch& launch) {
    const auto target = event.str("target"), id = event.str("id"), mode = event.str("mode");
    const auto key = "automatic:" + id;
    const auto job = sha256_hex((mode == "research" ? "research:" : "collection:") + key).substr(0, 32);
    // A research manifest can survive a crash before our transaction commits.
    // Adopt that exact job even when the permission to launch a new one has expired.
    const bool admitted = !inspect(mode, job).empty();
    auto reason = admitted ? std::string{} : check(state, rules, event, now);
    auto usage = load(state, "trigger-usage", target);
    const auto count = load(state, "trigger-allowance", event.str("authorization")).integer("launches");
    auto active = Value::array();
    if (const auto* held = usage.find("active"))
        for (const auto& one : held->as_array()) {
            const auto phase = inspect(one.str("mode"), one.str("id"));
            if (phase == "completed" || phase == "failed" || phase == "cancelled") continue;
            if (phase.empty() && one.str("mode") == "mission" && forgotten_mission(state, target, one.str("id"))) continue;
            active.push(one);
        }
    if (!admitted && reason.empty()) {
        const auto& rule = *rules.find(target);
        if (count >= rule.integer("max_launches")) reason = "launch_limit";
        else if (active.size() >= static_cast<size_t>(rule.integer("max_active"))) reason = "concurrency_limit";
        else if (usage.has("last") && now < usage.find("last")->as_number() + rule.integer("cooldown_seconds")) reason = "cooldown";
    }
    event.set("decided_at", now);
    if (reason.empty()) {
        event.set("job_id", job);
        event.set("key", key);
        if (!admitted) launch(event);
        event.set("state", "launched");
        active.push(fields({{"mode", mode}, {"id", job}}));
        put(state, "trigger-allowance", event.str("authorization"), fields({{"launches", count + 1}}));
        usage.set("last", now);
        usage.set("active", active);
        put(state, "trigger-usage", target, usage);
        state.control_set("trigger-job", job, id);
    } else {
        event.set("state", "refused");
        event.set("refusal", reason);
    }
    put(state, "trigger-events", id, event);
    state.control_erase("trigger-pending", id);
}
}  // namespace

Value bind(const Catalog& catalog, const std::string& policy, const Value& research_policies) {
    auto rules = catalog.rules;
    for (auto& [target, rule] : rules.members()) {
        const auto& plan = catalog.plans.at(target);
        rule.set("target", target);
        rule.set("mode", plan.mode);
        rule.set("profile_revision", plan.revision);
        rule.set("limits", plan.limits);
        rule.set("sites", plan.sites);
        rule.set("source_spec", catalog.plans.at(rule.str("watch")).spec.digest);
        rule.set("source_revision", catalog.plans.at(rule.str("watch")).revision);
        rule.set("policy_sha256", policy);
        if (plan.mode == "research") {
            if (research_policies.str(target).empty()) strict::refuse(target, "missing research service policy");
            rule.set("research_sha256", research_policies.str(target));
        }
        auto reviewed = rule;
        reviewed.erase("approval");
        reviewed.erase("enabled");
        rule.set("required_approval", ai::content_digest_of(reviewed));
    }
    return rules;
}

Value status(State& state, const Value& rules, double now) {
    auto out = rules;
    for (auto& [target, rule] : out.members()) {
        rule.set("refusal", refusal(state, target, rule, now));
        rule.set("launches", load(state, "trigger-allowance", rule.str("required_approval")).integer("launches"));
    }
    return out;
}

Value arm(const Value& rules, const Value& collection, const std::string& run_id) {
    if (collection.str("mode") != "standing" || !collection.has("profile")) return {};
    auto selected = Value::object();
    for (const auto& [target, rule] : rules.members())
        if (rule.find("enabled")->as_bool() && rule.str("watch") == collection.str("profile") &&
            rule.str("source_spec") == collection.str("spec_sha256") &&
            rule.str("source_revision") == collection.str("profile_revision")) selected.set(target, rule);
    if (!selected.size()) return {};
    return fields({{"collection_id", collection.str("id")}, {"run_id", run_id}, {"revision", collection.str("revision")},
                   {"spec_sha256", collection.str("spec_sha256")}, {"rules", selected}});
}

void observe(State& state, const Value& source, const Value& item, double now) {
    const auto* watch = item.find("watch");
    if (!watch || source.is_null() || watch->str("run_id") != source.str("collection_id") + "-" + source.str("run_id") ||
        watch->str("spec_sha256") != source.str("spec_sha256") || item.str("item_id").empty() || item.integer("version") < 1) return;
    for (const auto& [target, rule] : source.find("rules")->members()) {
        if (rule.str("change") != watch->str("change")) continue;
        const auto origin = fields({{"watch", rule.str("watch")}, {"site", watch->str("site_id")},
                                    {"item_id", item.str("item_id")}, {"version", item.integer("version")}});
        const auto observation = ai::content_digest_of(origin);
        const auto id = sha256_hex(observation + ":" + target);
        auto old = load(state, "trigger-events", id);
        if (old.size()) {
            old.set("duplicates_refused", old.integer("duplicates_refused") + 1);
            put(state, "trigger-events", id, old);
            continue;
        }
        auto event = origin;
        event.set("id", id);
        event.set("observation", observation);
        event.set("content_sha256", watch->str("content_sha256"));
        event.set("observed_at", now);
        for (auto key : {"collection_id", "run_id", "revision", "spec_sha256"}) event.set(key, source.str(key));
        for (auto key : {"mode", "target", "change", "profile_revision", "source_revision"}) event.set(key, rule.str(key));
        event.set("authorization", rule.str("required_approval"));
        auto reason = refusal(state, target, rule, now);
        if (rule.str("site") != watch->str("site_id")) reason = "out_of_scope";
        event.set("refusal", reason);
        event.set("state", "pending");
        put(state, "trigger-events", id, event);
        state.control_set("trigger-pending", id, "1");
    }
}

void dispatch(State& state, const Value& rules, double now, const Inspect& inspect, const Launch& launch) {
    for (const auto& [id, _] : state.control_list("trigger-pending", "", 16)) {
        try {
            state.transaction([&] {
                auto event = load(state, "trigger-events", id);
                settle(state, rules, std::move(event), now, inspect, launch);
            });
        } catch (const Denied& error) {
            state.transaction([&] {
                auto event = load(state, "trigger-events", id);
                event.set("refusal", error.what());
                event.set("decided_at", now);
                event.set("state", "refused");
                put(state, "trigger-events", id, event);
                state.control_erase("trigger-pending", id);
            });
        }
    }
}
}  // namespace ghn::profiles
