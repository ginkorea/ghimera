#include "delegated_jobs.hpp"

#include "delegated_evidence.hpp"
#include "record_json.hpp"
#include "research_service.hpp"
#include "state.hpp"

namespace ghn::delegation {
namespace {
using ai::fields;
Value load(State& state, const std::string& kind, const std::string& id) {
    auto saved = state.control_get(kind, id);
    if (!saved) throw std::invalid_argument("missing delegation state");
    return json::parse(*saved);
}

void put(State& state, const std::string& kind, const std::string& id, const Value& value) {
    state.control_set(kind, id, json::dump(value));
}

void settle(State& state, const std::string& run, const std::string& phase, const Value& result = {}) {
    auto status = fields({{"phase", phase}});
    if (!result.is_null()) status.set("return", result);
    state.transaction([&] {
        put(state, "delegation-status", run, status);
        if (phase == "accepted") {
            // The immutable research request and the private mission both own the bytes now.
            const auto id = load(state, "delegation-requests", run).str("collection_id");
            for (auto prefix : {"delegation-items:", "delegation-originals:", "delegation-digests:"})
                state.control_clear(prefix + id);
            state.control_erase("delegation-full", "mission-" + id);
            state.control_erase("delegation-owner", "mission-" + id);
            state.control_erase("provider-inflight", "mission-" + id);
        }
        state.control_erase("delegation-pending", run);
    });
}
}  // namespace

void admit(State& state, const Request& request, const std::string& key) {
    const auto& p = request.parameters;
    const auto run = p.str("run_id");
    const auto pending = state.control_list("delegation-pending", "", 256);
    long long active = 0;
    for (const auto& [_, saved] : pending)
        if (json::parse(saved).str("binding") == p.str("binding")) ++active;
    if (pending.size() >= 256 || active >= p.integer("max_concurrent")) throw std::length_error("delegation capacity");
    state.control_set("delegation-owner", "mission-" + p.str("collection_id"), run);
    put(state, "delegation-requests", run, p);
    put(state, "delegation-pending", run,
        fields({{"binding", p.str("binding")}, {"key", key}, {"sha256", request.id()}}));
    put(state, "delegation-status", run, fields({{"phase", "collecting"}}));
}

Value inspect(State& state, const std::string& run, research::RunService* runs) {
    auto p = load(state, "delegation-requests", run);
    auto out = load(state, "delegation-status", run);
    const auto id = p.str("collection_id");
    auto collection = load(state, "collections", id);
    out.set("request_sha256", ai::content_digest_of(p));
    out.set("request", p);
    out.set("usage", usage(state, p));
    out.set("collection_state", collection.str("state"));
    out.set("checkpoint", collection.str("active_run"));
    if (collection.has("recovery_hold")) out.set("hold", collection.str("recovery_hold"));
    if (auto mark = state.control_get("provider-inflight", "mission-" + id))
        out.set("unsettled_attempt", std::stoll(*mark));
    if (runs && out.str("phase") == "accepted") out.set("research_phase", runs->inspect(run).str("phase"));
    return out;
}

Value reconcile(State& state, const std::string& run, const Value& decision) {
    auto p = load(state, "delegation-requests", run);
    const auto id = p.str("collection_id");
    auto collection = load(state, "collections", id);
    auto mark = state.control_get("provider-inflight", "mission-" + id);
    if (collection.str("state") != "held" || collection.str("recovery_hold") != "provider_outcome_unknown" || !mark ||
        std::stoll(*mark) != decision.integer("attempt") ||
        decision.str("request_sha256") != ai::content_digest_of(p) || decision.str("action") != "retain_charge")
        throw std::invalid_argument("stale reconciliation");
    collection.set("state", collection.str("before_hold"));
    collection.erase("before_hold");
    collection.erase("recovery_hold");
    put(state, "delegation-reconciled:" + run, *mark, decision);
    state.control_erase("provider-inflight", "mission-" + id);
    put(state, "collections", id, collection);
    return collection;
}

// Only the controller calls this. Enqueue is independently idempotent if the
// process stops after the research manifest is durable but before settlement.
bool advance(State& state, const profiles::Catalog& catalog, const Value& rules, research::RunService* runs,
             long long now) {
    auto pending = state.control_list("delegation-pending", "", 256);
    for (const auto& [run, saved] : pending) {
        try {
            if (load(state, "delegation-status", run).str("phase") == "handoff_held") continue;
            auto admission = json::parse(saved);
            auto request = Request{load(state, "delegation-requests", run)};
            const auto& p = request.parameters;
            const auto id = p.str("collection_id");
            auto collection = load(state, "collections", id);
            auto status = collection.str("state");
            if (status == "failed" || status == "cancelled") {
                settle(state, run, status);
                continue;
            }
            if (status != "completed" || !collection.str("active_run").empty()) continue;
            if (!runs || request.id() != admission.str("sha256") || !request.approved(rules, now)) {
                settle(state, run, "authorization_refused");
                continue;
            }
            const auto record = load(state, "runs:" + id, "0000000000000001");
            if (!record.has("receipt")) throw std::invalid_argument("missing receipt");
            auto receipt = *record.find("receipt");
            auto* feed = receipt.find("feed");
            if (!feed || !feed->has("delivery_pending")) throw std::invalid_argument("missing delivery");
            if (feed->find("delivery_pending")->as_bool()) {
                // Delivery retries have their own run records and never acquire more source data.
                std::string after = record.str("id");
                for (;;) {
                    const auto history = state.control_list("runs:" + id, after, 64);
                    for (const auto& [ordinal, text] : history) {
                        after = ordinal;
                        auto retry = json::parse(text);
                        if (!retry.has("delivery_only") || !retry.has("receipt")) continue;
                        const auto* later = retry.find("receipt")->find("feed");
                        if (!later || !later->has("batches")) continue;
                        for (const auto& batch : later->find("batches")->as_array())
                            feed->find("batches")->push(batch);
                        if (auto pending = later->find("delivery_pending")) feed->set("delivery_pending", *pending);
                    }
                    if (history.size() < 64) break;
                }
                if (feed->find("delivery_pending")->as_bool()) {
                    put(state, "delegation-status", run,
                        fields({{"phase", "handoff_held"}, {"reason", "retry_delivery"}}));
                    continue;
                }
            }
            auto evidence = assemble(state, p, receipt);
            try {
                runs->submit_delegated(catalog.plans.at(p.str("caller")), admission.str("key"),
                                       p.str("research_sha256"), evidence);
            } catch (const std::exception&) {
                put(state, "delegation-status", run,
                    fields({{"phase", "handoff_held"}, {"reason", "research_admission_refused"}}));
                continue;
            }
            settle(state, run, "accepted", summary(evidence));
        } catch (const std::exception&) {
            put(state, "delegation-status", run, fields({{"phase", "handoff_held"}, {"reason", "verify_collection"}}));
        }
    }
    return !pending.empty();
}
}  // namespace ghn::delegation
