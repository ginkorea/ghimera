#include "item_evidence.hpp"

#include <algorithm>
#include "html.hpp"
#include "index.hpp"
#include "item.hpp"
#include "run_context.hpp"
#include "robots_entry.hpp"
#include "rx.hpp"

namespace ghn {

bool renders(const Site& site, const Response& response) {
    if (site.dynamic) {
        if (!site.render_html || response.content_type() != "text/html" ||
            std::ranges::none_of(site.seeds, [&](const auto& seed) {
                return (seed.kind == "list" || seed.kind == "item") && seed.url == response.final_url;
            }))
            return false;
        const auto& marker = site.dynamic->complete;
        return marker.empty() ||
               HtmlDoc(decode_body(response.body, response.header("content-type"))).select(marker).empty();
    }
    return site.render_html && response.content_type() == "text/html" &&
           (!site.render_when_needed || asks_for_javascript(response.body));
}

bool kept_by(const Selection& keep, const std::string& language, const std::string& text) {
    if (!keep.languages.empty()) {
        // A page whose language nothing could tell is kept: losing a site silently is worse than a stray page.
        const auto primary = ascii_lower(split(language, '-')[0]);
        if (!primary.empty() && primary != "und" &&
            std::find(keep.languages.begin(), keep.languages.end(), primary) == keep.languages.end())
            return false;
    }
    if (keep.keywords.empty()) return true;
    const auto words = ascii_lower(text);
    return std::any_of(keep.keywords.begin(), keep.keywords.end(),
                       [&](const auto& word) { return words.find(ascii_lower(word)) != std::string::npos; });
}

bool link_admitted(const Site& site, const std::string& url) {
    const auto parts = url_split(url);
    if ((parts.scheme != "http" && parts.scheme != "https") || parts.netloc.find('@') != std::string::npos ||
        !site.allows(url_host(url)))
        return false;
    return std::none_of(site.stop.begin(), site.stop.end(),
                        [&](const auto& p) { return Regex(p).search(url).has_value(); });
}

namespace {
// How robots rules were treated, and why: the item's provenance label and its reason.
std::pair<std::string, std::string> robots_record(const Site& site, const Got& got) {
    if (got.gate.api_terms) return {"api_terms", ""};
    if (site.robots.mode == "override")
        return {got.gate.override_label.empty() ? recipe_override_label(site.robots.decided_by)
                                                : got.gate.override_label,
                site.robots.reason};
    if (got.overridden) return {got.gate.override_label, got.gate.override_reason};
    return {"allowed", ""};
}

json::Value provenance(const Spec& spec, const Site& site, const std::string& user_agent, const std::string& robots,
                       const std::string& terms_id, double fetched_at) {
    json::Value p = json::Value::object();
    p.set("collector", kCollector);
    p.set("version", kVersion);
    p.set("fetched_at", utc_iso(fetched_at));
    p.set("user_agent", user_agent);
    p.set("rate", json::Value(site.pace.value_or(spec.pace).rate()));
    p.set("robots", robots);
    p.set("terms_decision_id", terms_id);
    return p;
}

}  // namespace

SourceOrigin source_origin(const Visit::RunState& run, const Site& site, const Got& got, const Transport& transport,
                           double fetched_at, ObservationFields fields) {
    const auto& spec = run.spec;
    const auto& response = got.response;
    const auto [robots, robots_reason] = robots_record(site, got);
    const bool declared = got.declared_ua || (got.gate.decision && got.gate.decision->ua == "declared");
    std::string impersonation = declared ? "none" : transport.impersonation(spec.impersonation_profile);
    std::string ua = declared                   ? declared_user_agent()
                     : !site.user_agent.empty() ? site.user_agent
                     : impersonation == "none"  ? browser_user_agent()
                                                : "impersonate:" + impersonation;
    auto p = provenance(spec, site, ua, robots, got.gate.decision ? got.gate.decision->id : "", fetched_at);
    auto w = json::Value::object();
    w.members().reserve(24);
    w.set("watch_id", spec.watch_id);
    w.set("spec_sha256", spec.digest);
    w.set("site_id", site.site_id);
    w.set("item_kind", fields.kind);
    w.set("run_id", run.run_id);
    w.set("change", fields.withdrawn ? "withdrawn" : (fields.version > 1 ? "changed" : "new"));
    w.set("final_url", response.final_url);
    w.set("http_status", response.status);
    w.set("content_type", response.content_type());
    w.set("content_sha256", fields.digest);
    w.set("body_sha256", fields.body_sha);
    w.set("extraction", fields.method);
    w.set("language_source", fields.language_source);
    w.set("published_raw", std::move(fields.published_raw));
    w.set("published_precision", std::move(fields.precision));
    if (fields.link_text) {
        w.set("link_text", *fields.link_text);
        w.set("links", std::move(fields.links));
    }
    w.set("egress", site.via_tor ? "tor" : run.egress);
    w.set("robots_reason", robots_reason);
    w.set("content_signal", got.robots ? got.robots->rules.content_signal() : "");
    w.set("impersonation", std::move(impersonation));
    return {std::move(p), std::move(w)};
}

json::Value http_record(const Response& r, const std::string& charset, const std::string& body_sha,
                        const IndexLink* index) {
    json::Value rec = json::Value::object();
    json::Value http = json::Value::object();
    http.set("status", r.status);
    http.set("content_type", r.content_type());
    if (!charset.empty()) http.set("charset", charset);
    http.set("etag", r.header("etag"));
    http.set("last_modified", r.header("last-modified"));
    http.set("request_url", r.url);
    http.set("final_url", r.final_url);
    json::Value headers = json::Value::object();
    for (const auto* name : {"content-type", "cache-control", "vary", "etag", "last-modified", "retry-after"})
        if (auto found = r.headers.find(name); found != r.headers.end()) headers.set(name, found->second);
    if (headers.size()) http.set("headers", std::move(headers));
    if (r.headers.count("set-cookie") || r.headers.count("content-security-policy") ||
        r.headers.count("content-security-policy-report-only"))
        http.set("needs_incumbent_http", true);
    json::Value hops = json::Value::array();
    for (const auto& h : r.hops)
        hops.push(h);
    http.set("hops", hops);
    if (r.truncated) http.set("truncated", true);
    rec.set("http", http);
    json::Value raw = json::Value::object();
    raw.set("sha256", body_sha.empty() ? sha256_hex(r.body) : body_sha);
    raw.set("bytes", static_cast<long long>(r.body.size()));
    rec.set("raw", raw);
    if (!r.browser_evidence.empty()) {
        // The person's browser showed this page; these are its document's bytes, not an HTTP body.
        http.set("source", "attended_browser");
        rec.set("http", http);
        rec.set("attended_browser", json::parse(r.browser_evidence));
    }
    if (!r.session.empty()) {
        auto names = json::Value::array();
        for (const auto& name : r.session)
            names.push(name);
        rec.set("session", std::move(names));
    }
    if (index) {
        auto discovery = json::Value::object();
        discovery.set("pointer_url", index->pointer_url);
        discovery.set("file_url", index->file_url);
        discovery.set("file_sha256", index->file_sha256);
        discovery.set("discovered_at", utc_iso(index->discovered_at));
        rec.set("index_discovery", std::move(discovery));
    }
    return rec;
}

std::string bcp47(const std::string& language) {
    return language == "und" ? "" : language;
}

}  // namespace ghn
