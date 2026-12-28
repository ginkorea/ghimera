#include "delegation.hpp"
#include "artifact_policy.hpp"

#include "record_json.hpp"
#include "strict.hpp"

namespace ghn::delegation {
namespace {
using strict::refuse;
constexpr long long last_second = 253402300799LL;

const profiles::Plan& require(const profiles::Catalog& catalog, strict::Model& m, const char* field, const char* mode) {
    const auto id = m.str(field, "", true);
    const auto found = catalog.plans.find(id);
    if (found == catalog.plans.end() || found->second.mode != mode)
        refuse(m.where() + "." + field, std::string("select an installed ") + mode + " profile");
    return found->second;
}
}  // namespace

Value validate(const profiles::Catalog& catalog, const std::string& name, const Value& raw) {
    strict::Model m(raw, "delegations." + name);
    const auto& caller = require(catalog, m, "caller", "research");
    const auto& target = require(catalog, m, "template", "mission");
    const auto& spec = target.spec;
    if (spec.sites.size() != 1 || spec.sites.front().seeds.size() != 1)
        refuse(m.where(), "select one dedicated site and one fixed seed per binding");
    const auto& site = spec.sites.front();
    const auto& seed = site.seeds.front();
    const bool comments = seed.kind == "item" && site.thread && !site.thread->comments_url.empty();
    const bool owner_pages = site.owner_post && site.owner_post->pages() && seed.kind == "owner_post";
    const bool messages = site.public_pages == PublicPages::archive && site.message_rows && seed.kind == "item";
    const bool artifact = seed.kind == "artifact" && seed.artifact.find("research_original")->as_bool();
    if (seed.kind == "artifact" && !artifact)
        refuse(m.where(), "the full original requires independent research_original approval");
    const bool channel = seed.video_channel && !seed.video_channel->enrichment && !seed.video_channel->comments;
    if (site.hosts.empty() || site.grounding || seed.elsewhere || site.render_html || site.media.capture ||
        (seed.api && spec.output().replay_only_api()) || site.references || !site.read_linked.empty() ||
        !(seed.api || seed.atproto_stream || channel || seed.telegram || artifact || comments || messages ||
          owner_pages))
        refuse(m.where(), "select one fixed API, stream, channel feed, session channel or separate discussion endpoint "
                          "or approved archive or owner-post page");
    if (m.boolean("enabled", false) && (!target.enabled || !caller.enabled))
        refuse(m.where(), "disable delegation before retiring a profile");
    m.str("approval", "");
    m.integer("expires_at", 0, 1, last_second);
    const auto clock = m.literal("clock", "published", {"published", "observed", "event", "captured"});
    if (artifact) {
        if (clock != "observed" && !(clock == "captured" && seed.artifact.has("target")))
            refuse(m.where(), "use observed time for original files or captured time for archive records");
    } else if (clock == "captured")
        refuse(m.where(), "captured time needs an archive");
    if (clock == "event" && !seed.atproto_stream) refuse(m.where(), "event time needs a stream timestamp");
    if (m.get("lookback_seconds"))
        m.integer("lookback_seconds", 0, 1, 31536000);
    else {
        auto from = m.integer("from", 0, 1, last_second - 1);
        m.integer("until", 0, from + 1, last_second);
    }
    auto requests =
        m.integer("max_requests", 0, 1,
                  std::min(target.limits.integer("max_requests"), caller.limits.integer("max_pages_per_round") - 1));
    m.integer("max_seconds", 0, 1, target.limits.integer("max_seconds"));
    m.integer("max_records", 0, 1, 256);
    auto bytes = m.integer("max_bytes", 0, requests, artifact && seed.artifact.has("size") ? 536871168 : 16777216);
    m.integer("max_concurrent", 1, 1, 32);
    const auto units = seed.api ? seed.api->request_units : 1;
    auto maximum = m.integer("max_units", 0, units, requests * units);
    if (artifact) artifacts::check_transfer(seed.artifact, maximum / units, bytes, m.where());
    m.finish();
    auto out = m.out();
    out.set("binding", name);
    out.set("operation", "read");
    if (artifact) out.set("artifact", seed.artifact);
    out.set("research_fields", json::Array{"title", "text", "language", "version_locator"});
    out.set("archive", artifact && seed.artifact.has("size") ? "records_and_verified_reference"
                                                             : "records_and_original_responses");
    out.set("site", site.site_id);
    out.set("site_sha256", target.sites.str(site.site_id));
    out.set("spec_sha256", spec.digest);
    out.set("route", messages ? "message_rows" : comments ? "discussion" : seed.kind);
    out.set("unit_cost", units);
    out.set("caller_revision", caller.revision);
    out.set("template_revision", target.revision);
    out.set("languages", *caller.research.find("request")->find("languages"));
    out.set("question_sha256", ai::content_digest_of(*caller.research.find("request")));
    return out;
}

Value bind(const profiles::Catalog& catalog, const std::string& deployment, const Value& policies) {
    auto result = catalog.delegations;
    for (auto& [id, rule] : result.members()) {
        rule.set("deployment", deployment);
        rule.set("research_sha256", policies.str(rule.str("caller")));
        auto reviewed = rule;
        reviewed.erase("enabled");
        reviewed.erase("approval");
        rule.set("required_approval", ai::content_digest_of(reviewed));
    }
    return result;
}

std::string Request::id() const {
    return ai::content_digest_of(parameters);
}
bool Request::approved(const Value& bindings, long long now) const {
    const auto* rule = bindings.find(parameters.str("binding"));
    return rule && rule->find("enabled")->as_bool() && now < rule->integer("expires_at") &&
           parameters.str("approval") == rule->str("required_approval") &&
           parameters.str("approval") == rule->str("approval") && parameters.str("caller") == rule->str("caller");
}

bool Request::includes(long long published, long long observed) const {
    auto time = parameters.str("clock") == "observed" ? observed : published;
    return time >= parameters.integer("from") && time < parameters.integer("until");
}

Request resolve(const Value& bindings, const std::string& caller, const Value& selection, const std::string& key,
                long long now) {
    strict::Model m(selection, "delegation");
    auto name = m.str("binding", "", true);
    const auto* rule = bindings.find(name);
    if (!rule || rule->str("caller") != caller || !Request{*rule}.approved(bindings, now))
        refuse(m.where(), "binding unavailable or renewal required");
    auto p = *rule;
    p.erase("enabled");
    p.erase("required_approval");
    auto grant = p;
    grant.erase("approval");
    p.set("grant", grant);
    if (p.has("lookback_seconds")) {
        p.set("from", now - p.integer("lookback_seconds"));
        p.set("until", now);
    }
    auto from = m.integer("from", p.integer("from"), p.integer("from"), p.integer("until") - 1);
    p.set("from", from);
    p.set("until", m.integer("until", p.integer("until"), from + 1, p.integer("until")));
    for (auto limit : {"max_requests", "max_seconds", "max_bytes", "max_records", "max_units"})
        p.set(limit, m.integer(limit, p.integer(limit), 1, p.integer(limit)));
    p.set("max_requests", std::min(p.integer("max_requests"), p.integer("max_units") / p.integer("unit_cost")));
    if (!p.integer("max_requests") || p.integer("max_bytes") < p.integer("max_requests"))
        refuse(m.where(), "insufficient budget for provider attempt");
    if (auto a = p.find("artifact"))
        artifacts::check_transfer(*a, p.integer("max_requests"), p.integer("max_bytes"), m.where());
    m.finish();
    p.set("schema", "ghimera.delegation/1");
    p.set("admitted_at", now);
    p.set("deadline", std::min<long long>(now + p.integer("max_seconds"), p.integer("expires_at")));
    p.set("run_id", sha256_hex("research:" + key).substr(0, 32));
    p.set("collection_id", sha256_hex("delegation:" + key).substr(0, 32));
    return {std::move(p)};
}
}  // namespace ghn::delegation
