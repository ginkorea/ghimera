#include "publication_feed.hpp"

#include <algorithm>
#include "sink.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;

Policy open(const std::string& path, const std::string& state, const std::string& out) {
    try {
        auto p = Policy::load(path);
        require(!state.empty() && !out.empty() && fs::absolute(state).lexically_normal() == p.state &&
                    fs::absolute(out).lexically_normal() == p.out,
                "publication_roots_mismatch");
        p.check_active();
        State db(p.state, false, true);
        Ledger(db).check(p);
        return p;
    } catch (const Refusal&) {
        throw;
    } catch (const std::exception&) {
        throw Refusal("publication_unavailable");
    }
}

namespace {
std::optional<Manifest> route(const Policy& p, const std::string& mode, const Spec& s, bool raw_store) {
    auto m = p.select(mode, s.record_source, s.watch_id, s.digest);
    // A request may never use the source's ordinary standing authorization.
    if (!m && mode == "request") {
        for (const auto& g : p.grants)
            require(SourceId{g.source} != s.source_id() || (g.mode != "request" && g.mode != "standing"),
                    "missing_request_binding");
    }
    if (!m) return {};
    require(m->approval.originals != "required" || raw_store, "originals_need_raw_store");
    require(!s.wants_board_origin() || (m->approval.protected_data && m->approval.originals != "digest"),
            "protected_origin_denied");
    return m;
}
}  // namespace

void preflight(const Policy& p, const std::string& mode, const Spec& spec, bool raw_store) {
    route(p, mode, spec, raw_store);
}

std::string bind(SinkConfig& sink, const Policy& p, State& state, const Spec& s, bool request) {
    p.check_storage();
    sink.publication = &p;
    const auto mode = sink.mission_evidence ? "mission" : request ? "request" : "standing";
    auto grant = route(p, mode, s, sink.raw_store);
    if (!grant) return {};
    sink.publication_pin = grant->approval.sha256;
    require(!Ledger(state).full(p.limits, grant->destination), "publication_backpressure");
    return grant->destination;
}

// A shared source queue may be drained by a different watch. Only the
// approval pinned on the staged row can select a publication destination.
std::optional<Manifest> pinned(const Policy* p, const std::string& pin, const std::string& source,
                               const json::Value& first, bool mission) {
    if (pin.empty()) return {};
    require(p, "publication_policy_required");
    auto match =
        std::find_if(p->grants.begin(), p->grants.end(), [&](const auto& row) { return row.approval.sha256 == pin; });
    require(match != p->grants.end(), "approval_changed");
    auto* watch = first.find("watch");
    require(watch && ((match->mode == "mission") == mission) && match->mode != "research", "wrong_delivery_scope");
    auto grant = p->select(match->mode, source, watch->str("watch_id"), watch->str("spec_sha256"));
    require(grant && grant->approval.sha256 == pin, "approval_changed");
    p->check_storage();
    return grant;
}
}  // namespace ghn::publication
