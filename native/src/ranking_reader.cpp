#include "source_readers.hpp"

#include <algorithm>
#include <climits>

#include "ranking.hpp"
#include "schedule.hpp"
#include "run_context.hpp"

namespace ghn {

void SourceReaders::emit_ranked_chart(Run& run, const Site& site, const Seed& seed) {
    const auto& mapping = *seed.ranked_chart;
    const auto& zone = site.extraction.timezone;
    auto local_day = [&](double t) { return utc_iso(t + zone_offset(zone, t)).substr(0, 10); };
    const auto request_day = local_day(engine_.pacer_.now());
    const auto page_scope = "ranked_html:" + run.spec.watch_id + ":" + run.spec.digest + ":" + site.site_id + ":";
    const auto snapshot_scope = "ranked_html_snapshot";
    const auto request_key = page_scope + request_day;
    const auto held = engine_.state_.page(request_key);
    const auto saved = json::parse(engine_.state_.control_get(snapshot_scope, request_key).value_or("{}"));
    const auto saved_date = saved.str("chart_date");
    const auto saved_version = saved.integer("item_version");
    auto same_chart_version = [&] {
        if (saved_date.empty() || saved_version <= 0 || saved.str("snapshot_sha256").empty()) return false;
        const auto item = engine_.state_.item(run.spec.watch_id, site.site_id + ":" + saved_date);
        return item && item->version == saved_version && item->item_id == saved.str("item_id") &&
            item->content_sha256 == saved.str("item_sha256");
    };
    Headers headers;
    if (held && held->response_url == seed.url && saved.str("body_sha256") == held->body_sha256 &&
        same_chart_version()) {
        if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
        if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
    }
    auto got = engine_.get(run, site, seed.url, headers, false, nullptr, 0, nullptr, [](const auto&) { return false; });
    if (!got.ok || (engine_.options_.cancelled && engine_.options_.cancelled())) return;
    const auto& response = got.response;
    const auto observed = engine_.pacer_.now();
    const auto day = local_day(observed);
    auto observation = json::Value::object();
    observation.set("observed_at", utc_iso(observed));
    observation.set("observation_date", day);
    observation.set("http_status", response.status);
    auto record_observation = [&](const std::string& body_digest) {
        observation.set("body_sha256", body_digest);
        std::lock_guard<std::mutex> lock(run.mu);
        run.ranked_charts.set(site.site_id, std::move(observation));
    };
    if (response.status == 304 && !response.truncated && held && !headers.empty() &&
        day == request_day && direct_response(response, seed.url)) {
        bool refreshed = false;
        engine_.state_.transaction([&] {
            if (!same_chart_version()) return;
            const auto etag = response.header("etag");
            const auto modified = response.header("last-modified");
            engine_.state_.save_page(request_key, etag.empty() ? held->etag : etag,
                             modified.empty() ? held->last_modified : modified, held->body_sha256, observed, seed.url);
            refreshed = true;
        });
        if (refreshed) {
            observation.set("chart_date", saved_date);
            observation.set("snapshot_sha256", saved.str("snapshot_sha256"));
            record_observation(held->body_sha256);
            run.count(site, "ranked_charts_not_modified");
            return;
        }
    }
    const auto mime = response.content_type();
    if (response.status != 200 || response.truncated || !direct_response(response, seed.url) ||
        (mime != "text/html" && mime != "application/xhtml+xml")) {
        run.refuse(seed.url, "ranked_chart_unavailable", "expected a complete HTTP 200 HTML page");
        return;
    }
    RawBody raw{sha256_hex(response.body), mime, response.body, run.spec.record_source};
    std::string charset;
    RankedChart chart;
    try {
        decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
        chart = engine_.pages_->chart(run.spec, site, response.body, response.header("content-type"), response.final_url, day);
    } catch (const std::exception& error) {
        run.refuse(seed.url, "ranked_chart_unreadable", error.what());
        return;
    }
    if (engine_.options_.cancelled && engine_.options_.cancelled()) return;

    const auto key = site.site_id + ":" + chart.day;
    auto evidence = json::Value::object();
    evidence.set("schema", "ghimera.ranked-chart/1");
    evidence.set("kind", mapping.kind);
    evidence.set("chart_id", site.site_id);
    evidence.set("chart_name", mapping.name);
    evidence.set("chart_date", chart.day);
    evidence.set("chart_timezone", zone);
    evidence.set("date_basis", mapping.date.empty() ? "observed" : "provider");
    evidence.set("rows", std::move(chart.rows));
    EventRecord event;
    event.item_kind = "ranked_chart";
    event.revision = sha256_hex(canonical_bytes(evidence));
    observation.set("chart_date", chart.day);
    observation.set("snapshot_sha256", event.revision);
    evidence.set("snapshot_sha256", event.revision);
    evidence.set("observed_at", utc_iso(observed));
    event.fetched_at = observed;
    event.provider = json::Value::object();
    event.provider.set("ranking", std::move(evidence));
    const auto& lang = site.extraction.language;
    Extracted content{mapping.name, {}, {}, std::move(chart.text), lang.empty() ? "und" : lang,
                      lang.empty() ? "ranked_html" : "declared", std::move(chart.links), {}, "ranked_html"};
    auto checkpoint = [&] {
        const auto page_key = page_scope + day;
        // The recipe-specific HTTP cache can survive a change to the shared item.
        const auto item = engine_.state_.item(run.spec.watch_id, key);
        if (!item) throw std::logic_error("ranked chart checkpoint requires a saved item");
        auto snapshot = json::Value::object();
        snapshot.set("chart_date", chart.day);
        snapshot.set("snapshot_sha256", event.revision);
        snapshot.set("body_sha256", raw.sha256);
        snapshot.set("item_id", item->item_id);
        snapshot.set("item_version", item->version);
        snapshot.set("item_sha256", item->content_sha256);
        engine_.state_.save_page(page_key, response.header("etag"), response.header("last-modified"),
                         raw.sha256, observed, seed.url);
        engine_.state_.control_set(snapshot_scope, page_key, json::dump(snapshot));
    };
    const auto prior = engine_.state_.item(run.spec.watch_id, key);
    const bool emitted = engine_.emit_extracted(run, site, key, prior, false, seed.url, "", got, std::move(content), raw,
                                        charset, &event, nullptr, nullptr, checkpoint);
    record_observation(raw.sha256);
    if (emitted && !engine_.options_.stage_items) {
        std::lock_guard<std::mutex> lock(run.mu);
        run.raw.push_back(std::move(raw));
    }
    run.count(site, "ranked_charts_read");
}

}  // namespace ghn
