#include "item_evidence.hpp"

#include <algorithm>
#include "html.hpp"
#include "index.hpp"
#include "item.hpp"
#include "media.hpp"
#include "record_contract.hpp"
#include "url.hpp"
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

std::string item_key(const Site& site, const std::string& url) {
    if (!site.item_id_pattern.empty()) {
        Regex re(site.item_id_pattern);
        if (auto m = re.search(url)) {
            auto id = m->named("id");
            if (id && !id->empty()) return site.site_id + ":" + *id;
        }
    }
    return site.site_id + ":" + canonical_url(url);
}

std::string item_identity(const Spec& spec, const std::string& key) {
    return spec.record_source + "." + spec.watch_id + "." + sha256_hex(spec.watch_id + "\n" + key).substr(0, 32);
}

std::string content_digest(const std::string& title, const std::string& published_at, const std::string& body) {
    return sha256_hex(collapse(title) + "\n" + published_at + "\n" + collapse(body));
}

json::Value event_fields(const EventRecord& event) {
    auto fields = json::Value::object();
    if (event.start) fields.set("start", event.start->iso);
    if (event.end) fields.set("end", event.end->iso);
    if (!event.organiser.empty()) fields.set("organiser", event.organiser);
    return fields;
}

std::string observed_content_digest(const std::string& title, const std::string& published, const std::string& body,
                                    const json::Value& links, const json::Value& event) {
    auto digest = content_digest(title, published, body);
    if (links.size()) digest = sha256_hex(digest + "\n" + json::dump(links));
    if (event.size()) digest = sha256_hex(digest + "\n" + canonical_bytes(event));
    return digest;
}

// The order and encodings below are part of the persisted version identity.
static std::string revision_digest(const Extracted& ex, const std::string& url, const std::string& published_at,
                                   const json::Value& links, const json::Value& dates, const EventRecord* event) {
    std::string digest = observed_content_digest(ex.title, published_at, ex.body, links, dates);
    if (event && (!event->author.is_null() || !event->thread.is_null()))
        digest = sha256_hex(digest + "\n" + canonical_bytes(event->author) + "\n" + canonical_bytes(event->thread));
    if (event && !event->item_id.empty())
        digest = sha256_hex(digest + "\n" + url + "\n" + canonical_bytes(event->community) + "\n" +
                            canonical_bytes(event->media));
    if (event && !event->revision.empty()) digest = sha256_hex(digest + "\n" + event->revision);
    if (event) {
        if (const auto* evidence = event->provider.find("document_parse"))
            digest = sha256_hex(digest + "\n" + canonical_bytes(*evidence));
        if (const auto* parent_key = event->provider.find("api_parent_record_key"))
            digest = sha256_hex(digest + "\n" + canonical_bytes(*parent_key));
    }
    if (event && (!event->language.empty() || !event->place.is_null() || !event->reach.is_null())) {
        auto reach = event->reach;
        reach.erase("captured_at");
        digest = sha256_hex(digest + "\n" + ex.language + "\n" + canonical_bytes(event->place) + "\n" +
                            canonical_bytes(reach));
    }
    return digest;
}

ItemObservation observe_item(const Spec& spec, const Site& site, const std::string& url, Extracted& ex,
                             const EventRecord* event) {
    std::erase_if(ex.links, [](const auto& link) { return !is_authored_http_url(link); });
    // The extracted and redacted body is the source of literal links.
    if (spec.output().links_from_text() &&
        (!event || event->provider.has("render") || event->provider.has("document_parse") ||
         site.keeps_discovery_url() || ex.method == "api" || ex.method == "records"))
        append_http_links(ex.links, plain_http_links(ex.body),
                          static_cast<size_t>(site.extraction.max_links ? site.extraction.max_links : 200));
    std::string published_at = ex.published ? ex.published->iso : "";
    json::Value links = json::Value::array();
    links.as_array().reserve(ex.links.size());
    for (const auto& link : ex.links)
        links.push(link);
    auto dates = event ? event_fields(*event) : json::Value{};
    auto digest = event && event->authoritative_revision ? event->revision
                                                         : revision_digest(ex, url, published_at, links, dates, event);
    if (!ex.media.empty()) digest = media_content_digest(sha256_hex(digest + "\n" + ex.author), ex.media);
    return {std::move(published_at), std::move(dates), std::move(links), std::move(digest)};
}

void add_item_details(json::Value& item, const Site& site, const Extracted& ex, const EventRecord* event,
                      double fetched_at) {
    if (!site.public_archive() && !ex.author.empty()) {
        json::Value a = json::Value::object();
        a.set("name", ex.author);
        item.set("author", std::move(a));
    }
    if (event && !event->author.is_null()) item.set("author", event->author);
    if (event && !event->thread.is_null()) item.set("thread", event->thread);
    json::Value community = json::Value::object();
    community.set("id", site.site_id);
    community.set("kind", site.public_archive() ? "channel" : "outlet");
    if (event && !event->community.is_null()) community = event->community;
    item.set("community", std::move(community));
    if (event && !event->media.is_null()) item.set("media", event->media);
    if (event && !event->engagement.is_null()) {
        auto engagement = event->engagement;
        if (!engagement.has("captured_at")) engagement.set("captured_at", utc_iso(fetched_at));
        item.set("engagement", std::move(engagement));
    }
    if (event && !event->reach.is_null()) {
        auto reach = event->reach;
        if (!reach.has("captured_at")) reach.set("captured_at", utc_iso(fetched_at));
        item.set("reach", std::move(reach));
    }
    if (event && !event->place.is_null()) item.set("place", event->place);
    if (event && !event->collected_via.empty()) item.set("collected_via", event->collected_via);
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

json::Value http_record(const Response& r, const std::string& charset, const RawBody& original,
                        const IndexLink* index) {
    json::Value rec = json::Value::object();
    json::Value http = json::Value::object();
    http.members().reserve(12);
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
    hops.as_array().reserve(r.hops.size());
    for (const auto& h : r.hops)
        hops.push(h);
    http.set("hops", std::move(hops));
    if (r.truncated) http.set("truncated", true);
    if (!r.browser_evidence.empty()) http.set("source", "attended_browser");
    rec.set("http", std::move(http));
    json::Value raw = json::Value::object();
    // Readers may transfer the response body or reuse a validated original on 304.
    raw.set("sha256", original.sha256.empty() ? sha256_hex(original.body) : original.sha256);
    raw.set("bytes", static_cast<long long>(original.body.size()));
    rec.set("raw", std::move(raw));
    if (!r.browser_evidence.empty()) rec.set("attended_browser", json::parse(r.browser_evidence));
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
