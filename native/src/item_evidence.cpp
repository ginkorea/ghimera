#include "item_evidence.hpp"

#include <algorithm>
#include "html.hpp"
#include "index.hpp"
#include "item.hpp"
#include "run_context.hpp"
#include "rx.hpp"

namespace ghn {

bool renders(const Site& site, const Response& response) {
    if (site.dynamic) {
        if (!site.render_html || response.content_type() != "text/html" ||
            std::ranges::none_of(site.seeds, [&](const auto& seed) {
                return (seed.kind == "list" || seed.kind == "item") && seed.url == response.final_url;
            })) return false;
        const auto& marker = site.dynamic->complete;
        return marker.empty() || HtmlDoc(decode_body(response.body, response.header("content-type"))).select(marker).empty();
    }
    return site.render_html && response.content_type() == "text/html" &&
           (!site.render_when_needed || asks_for_javascript(response.body));
}

bool kept_by(const Selection& keep, const std::string& language, const std::string& text) {
    if (!keep.languages.empty()) {
        // A page whose language nothing could tell is kept: losing a site silently is worse than a stray page.
        const auto primary = ascii_lower(split(language, '-')[0]);
        if (!primary.empty() && primary != "und" &&
            std::find(keep.languages.begin(), keep.languages.end(), primary) == keep.languages.end()) return false;
    }
    if (keep.keywords.empty()) return true;
    const auto words = ascii_lower(text);
    return std::any_of(keep.keywords.begin(), keep.keywords.end(),
                       [&](const auto& word) { return words.find(ascii_lower(word)) != std::string::npos; });
}

bool link_admitted(const Site& site, const std::string& url) {
    const auto parts = url_split(url);
    if ((parts.scheme != "http" && parts.scheme != "https") || parts.netloc.find('@') != std::string::npos ||
        !site.allows(url_host(url))) return false;
    return std::none_of(site.stop.begin(), site.stop.end(), [&](const auto& p) { return Regex(p).search(url).has_value(); });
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
        if (auto found = r.headers.find(name); found != r.headers.end())
            headers.set(name, found->second);
    if (headers.size()) http.set("headers", std::move(headers));
    if (r.headers.count("set-cookie") || r.headers.count("content-security-policy") ||
        r.headers.count("content-security-policy-report-only"))
        http.set("needs_incumbent_http", true);
    json::Value hops = json::Value::array();
    for (const auto& h : r.hops) hops.push(h);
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
        for (const auto& name : r.session) names.push(name);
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

std::string bcp47(const std::string& language) { return language == "und" ? "" : language; }

}  // namespace ghn
