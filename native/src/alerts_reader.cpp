#include "compat/events.hpp"
#include "source_readers.hpp"

#include <algorithm>
#include <climits>

#include "api.hpp"
#include "first_alert.hpp"
#include "pageviews.hpp"
#include "sse.hpp"
#include "run_context.hpp"

namespace ghn {

void SourceReaders::emit_first_alert(Run& run, const Site& site) {
    const auto& plan = *site.first_alert;
    const auto& spec = run.spec;
    const auto& endpoint = site.seeds.front().url;
    if (engine_.options_.primary_delivery_room && engine_.options_.primary_delivery_room() <= 0) {
        run.count(site, "first_alert_delivery_deferred");
        return;
    }
    if (plan.pageviews) {
        emit_pageviews(run, site);
        return;
    }
    if (plan.edit_stream) {
        emit_edit_events(run, site);
        return;
    }
    if (plan.maritime) {
        emit_maritime(run, site);
        return;
    }
    if (plan.movement) {
        emit_aircraft(run, site);
        return;
    }
    const bool paged = plan.format == EventFormat::annotations;
    Seed authenticated;
    authenticated.url = endpoint;
    std::optional<ApiCredential> credential;
    if (paged) {
        ApiRecipe auth;
        auth.credential_env = plan.credential_env;
        auth.credential_header = "Authorization";
        auth.credential_prefix = "Bearer ";
        authenticated.api = auth;
        credential = api_credential(auth);
        if (!credential) {
            run.refuse(endpoint, "api_credential_unavailable");
            return;
        }
    }
    struct Page {
        Got got;
        std::vector<EventRecord> events;
        RawBody raw;
    };
    std::vector<Page> collected;
    const auto now = engine_.pacer_.now();
    const auto stop = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    bool complete = false;
    for (int page = 0; page < (paged ? plan.max_pages : 1) && !stop(); ++page) {
        const auto url = first_alert_url(plan, endpoint, now, page);
        Got got;
        if (paged) {
            const auto host = public_http_host(url);
            if (!site.allows(host)) {
                run.refuse(endpoint, "first_alert_out_of_scope");
                return;
            }
            got.gate = engine_.decisions_.gate(spec.record_source, host, site.terms_decision);
            if (!got.gate.ok || !got.gate.api_terms) {
                run.refuse(endpoint, got.gate.ok ? "api_terms_required" : got.gate.code);
                return;
            }
            got.ok = engine_.paced(run, site, url, credential->headers, got.response, nullptr, got.gate, true, nullptr,
                                   nullptr, 0, &authenticated);
        } else
            got = engine_.get(run, site, url, {});
        if (!got.ok || stop()) return;
        auto& response = got.response;
        if (response.status != 200 || response.truncated ||
            (credential && response.body.find(credential->secret) != std::string::npos)) {
            run.refuse(endpoint, "first_alert_page_unavailable", "provider poll did not return a complete usable page");
            return;
        }
        try {
            auto decoded = first_alert_page(plan, response.body, response.final_url);
            for (auto& event : decoded.events)
                event.fetched_at = engine_.pacer_.now();
            RawBody raw{sha256_hex(response.body), response.content_type(), "", spec.record_source};
            std::string{}.swap(response.body);
            collected.push_back({std::move(got), std::move(decoded.events), std::move(raw)});
            run.count(site, "first_alert_pages");
            if (!paged || decoded.rows < static_cast<size_t>(plan.page_size)) {
                complete = true;
                break;
            }
        } catch (const std::exception&) {
            run.refuse(endpoint, "first_alert_payload_unreadable",
                       "provider poll did not match the First Alert event contract");
            return;
        }
    }
    if (!complete) {
        if (!stop()) run.refuse(endpoint, "first_alert_incomplete_coverage", "provider pagination reached its bound");
        return;
    }
    std::set<std::string> new_items;
    for (auto& page : collected) {
        std::erase_if(page.events, [&](const EventRecord& event) { return !first_alert_selected(plan, event); });
        for (const auto& event : page.events)
            if (!engine_.state_.item(spec.watch_id, event.item_id)) new_items.insert(event.item_id);
    }
    if (engine_.state_.item_count(spec.watch_id) + static_cast<long long>(new_items.size()) > plan.max_history) {
        run.refuse(endpoint, "first_alert_history_bound", "event history would exceed the configured bound");
        return;
    }
    for (auto& page : collected)
        for (auto& event : page.events) {
            if (stop()) return;
            auto known = engine_.state_.item(spec.watch_id, event.item_id);
            Extracted data{event.title, event.published,        "", std::move(event.body), event.language,
                           "declared",  std::move(event.links), {}, "first_alert_http"};
            engine_.emit_extracted(run, site, event.item_id, known, false, event.url, "", page.got, std::move(data),
                                   page.raw, "", &event);
        }
}

void SourceReaders::emit_aircraft(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& spec = run.spec;
    const auto& endpoint = site.seeds.front().url;
    const auto stop = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    auto got = engine_.get(run, site, endpoint, {{"Accept", "application/json"}});
    if (!got.ok || stop()) return;
    if (got.response.status != 200 || got.response.truncated) {
        run.refuse(endpoint, "first_alert_page_unavailable", "aircraft poll did not return a complete snapshot");
        return;
    }
    const auto now = engine_.pacer_.now();
    const RawBody digest{sha256_hex(got.response.body), got.response.content_type(), "", spec.record_source};
    auto publish = [&](const std::vector<MovementAlert>& alerts) {
        std::string{}.swap(got.response.body);
        return publish_movement(run, site, got, digest, now, alerts);
    };
    MovementMemory local;
    auto& movement = engine_.options_.movement ? *engine_.options_.movement : local;
    // The mode is part of the key even if a caller uses a standing watch ID that resembles a mission.
    const auto key = engine_.options_.page_namespace.empty() ? "standing:" + spec.watch_id
                                                             : "mission:" + engine_.options_.page_namespace;
    try {
        movement.aircraft(key, spec.digest, *recipe.movement, got.response.body, now, publish);
    } catch (const std::invalid_argument&) {
        run.refuse(endpoint, "movement_snapshot_refused",
                   "aircraft snapshot or its resulting region membership exceeded the route contract");
    }
}

bool SourceReaders::publish_movement(Run& run, const Site& site, const Got& got, const RawBody& digest, double observed,
                                     const std::vector<MovementAlert>& alerts) {
    const auto& recipe = *site.first_alert;
    const auto& watch = run.spec.watch_id;
    const auto stop = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    std::vector<std::pair<EventRecord, std::optional<SeenItem>>> selected;
    long long new_items = 0;
    for (const auto& alert : alerts) {
        auto event = first_alert_movement_event(recipe, alert);
        if (!first_alert_selected(recipe, event)) continue;
        event.fetched_at = observed;
        auto known = engine_.state_.item(watch, event.item_id);
        if (!known) ++new_items;
        selected.emplace_back(std::move(event), std::move(known));
    }
    if (engine_.state_.item_count(watch) + new_items > recipe.max_history) {
        run.refuse(site.seeds.front().url, "first_alert_history_bound",
                   "event history would exceed the configured bound");
        return false;
    }
    for (auto& [event, known] : selected) {
        if (stop()) return false;
        Extracted data{event.title, event.published,        "", std::move(event.body), event.language,
                       "declared",  std::move(event.links), {}, "first_alert_http"};
        engine_.emit_extracted(run, site, event.item_id, known, false, event.url, "", got, std::move(data), digest, "",
                               &event);
    }
    return !stop();
}

void SourceReaders::emit_maritime(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& stream = *recipe.maritime;
    const auto& spec = run.spec;
    const auto& endpoint = site.seeds.front().url;
    const auto host = public_http_host(endpoint);
    Got got;
    got.gate = engine_.decisions_.gate(spec.record_source, host, site.terms_decision);
    got.declared_ua = true;
    if (!got.gate.ok || !got.gate.api_terms) {
        run.refuse(endpoint, got.gate.ok ? "api_terms_required" : got.gate.code);
        return;
    }
    auto* worker = engine_.options_.worker;
    if (!engine_.options_.ais_worker || !worker || !worker->supports(compat::events::window)) {
        run.refuse(endpoint, compat::events::no_worker);
        return;
    }
    const auto stop = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    auto args = json::Value::object();
    args.set("url", endpoint);
    args.set("terms_decision", got.gate.decision->id);
    args.set("stream_seconds", stream.stream_seconds);
    args.set("max_reports", stream.max_reports);
    args.set("timeout_seconds", spec.timeout_seconds);
    args.set("max_wire_bytes", spec.max_body_bytes);
    const auto result_limit = std::min<long long>(8 * 1024 * 1024, spec.max_body_bytes);
    args.set("max_result_bytes", result_limit);
    args.set("watchlist", json::Array(recipe.movement->watchlist.begin(), recipe.movement->watchlist.end()));
    auto regions = json::Value::array();
    for (const auto& region : recipe.movement->regions) {
        auto row = json::Value::object();
        row.set("name", region.name);
        row.set("country", region.country);
        row.set("south", region.south);
        row.set("west", region.west);
        row.set("north", region.north);
        row.set("east", region.east);
        regions.push(std::move(row));
    }
    args.set("regions", std::move(regions));
    auto pace = spec.pace;
    if (got.gate.decision->max_rate > 0) pace.min_delay = std::max(pace.min_delay, 1.0 / got.gate.decision->max_rate);
    pace.max_delay = std::max(pace.max_delay, pace.min_delay);
    bool granted = false, refused = false;
    std::optional<Pacer::Slot> slot;
    const auto permit = [&](const std::string& action) {
        if (action != compat::events::connect || granted || refused) {
            refused = true;
            return false;
        }
        try {
            slot.emplace(engine_.pacer_, host, pace, stop, [&] {
                if (engine_.options_.request_time && engine_.options_.request_time() <= stream.stream_seconds + 0.25)
                    throw HostUnavailable(host, "acquisition_stopped");
            });
        } catch (const HostUnavailable& why) {
            run.refuse(endpoint, why.reason());
            refused = true;
            return false;
        }
        granted = true;
        run.add(host, "requests");
        return true;
    };
    json::Value result;
    try {
        result = run.call_worker(*worker, compat::events::window, std::move(args),
                                 spec.timeout_seconds + stream.stream_seconds + 1, stop, permit);
    } catch (const std::exception&) {
        run.refuse(endpoint, compat::events::incomplete, "maritime worker did not finish its observation");
        return;
    }
    slot.reset();
    if (stop() || refused) return;
    const auto retry = result.integer("retry_after", 0);
    if (granted && result.str("outcome") == "deferred" && retry > 0 && retry <= 31 * 86400) {
        engine_.pacer_.throttled(host, pace, 0, std::to_string(retry));
        run.add(host, "throttled");
    }
    const auto* reports = result.find("reports");
    if (!granted || result.str("outcome") != "done" || !reports || !reports->is_array() ||
        reports->size() > static_cast<size_t>(stream.max_reports)) {
        run.refuse(endpoint, compat::events::incomplete,
                   "maritime worker did not return a complete bounded observation");
        return;
    }
    auto encoded = json::dump(*reports);
    if (encoded.size() > static_cast<size_t>(result_limit)) {
        run.refuse(endpoint, compat::events::limit);
        return;
    }
    const auto now = engine_.pacer_.now();
    const RawBody digest{sha256_hex(encoded), "application/json", "", spec.record_source};
    std::string{}.swap(encoded);
    got.response.url = got.response.final_url = endpoint;
    got.response.status = 101;
    got.response.headers["content-type"] = "application/json";
    run.put(host, "last_status", 101);
    MovementMemory local;
    auto& movement = engine_.options_.movement ? *engine_.options_.movement : local;
    const auto key = engine_.options_.page_namespace.empty() ? "standing:" + spec.watch_id
                                                             : "mission:" + engine_.options_.page_namespace;
    try {
        movement.maritime(key, spec.digest, *recipe.movement, reports->as_array(), now,
                          [&](const auto& alerts) { return publish_movement(run, site, got, digest, now, alerts); });
    } catch (const std::invalid_argument&) {
        run.refuse(endpoint, "movement_snapshot_refused",
                   "maritime reports or resulting region membership exceeded the route contract");
    }
}

void SourceReaders::emit_edit_events(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& spec = run.spec;
    const auto& watch = spec.watch_id;
    const auto& endpoint = site.seeds.front().url;
    const auto stop = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    EditWindows windows(*recipe.edit_stream);
    EventStreamBody stream(
        {static_cast<double>(recipe.edit_stream->stream_seconds), stop},
        [&](double started) { windows.begin(started); }, [&](const std::string& frame) { windows.observe(frame); });
    const auto got =
        engine_.get(run, site, endpoint, {{"Accept", "text/event-stream"}, {"Accept-Encoding", "identity"}}, false,
                    nullptr, 0, &stream);
    if (!got.ok || stop()) return;
    if (got.response.status != 200 || got.response.truncated || !got.response.stream_complete) {
        run.refuse(endpoint, compat::events::changes_incomplete,
                   "edit stream ended without a complete observation window");
        return;
    }
    auto alerts = windows.events(recipe);
    std::erase_if(alerts.events, [&](const auto& event) { return !first_alert_selected(recipe, event); });
    std::vector<std::optional<SeenItem>> known;
    for (const auto& event : alerts.events)
        known.push_back(engine_.state_.item(watch, event.item_id));
    if (engine_.state_.item_count(watch) + std::count(known.begin(), known.end(), std::nullopt) > recipe.max_history) {
        run.refuse(endpoint, "first_alert_history_bound", "event history would exceed the configured bound");
        return;
    }
    const RawBody digest{stream.digest(), got.response.content_type(), "", spec.record_source};
    for (size_t i = 0; i < alerts.events.size(); ++i) {
        if (stop()) return;
        auto& event = alerts.events[i];
        Extracted data{event.title, event.published,        "", std::move(event.body), event.language,
                       "declared",  std::move(event.links), {}, "first_alert_http"};
        engine_.emit_extracted(run, site, event.item_id, known[i], false, event.url, "", got, std::move(data), digest,
                               "", &event);
    }
    run.count(site, compat::events::observed);
}

void SourceReaders::emit_pageviews(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& plan = *recipe.pageviews;
    const auto& watch = run.spec.watch_id;
    const auto& endpoint = site.seeds.front().url;
    const auto saved = engine_.state_.control_get("first_alert_pageviews", watch);
    const auto checkpoint = saved ? json::parse(*saved) : json::Value::object();
    auto hour = saved ? pageview_hour(checkpoint.str("next_hour")) : std::optional<long long>(plan.hourly_start);
    if (!hour) {
        run.refuse(endpoint, "pageviews_checkpoint_invalid");
        return;
    }
    if (checkpoint.has("publishing") && checkpoint.str("publishing") != run.spec.digest) {
        run.refuse(endpoint, "pageviews_revision_in_progress",
                   "finish the current hour under its original recipe revision");
        return;
    }
    auto profile = json::Value::array();
    profile.push(endpoint);
    profile.push(plan.baseline_windows);
    for (const auto& [language, title] : plan.pages)
        profile.push(json::Value(json::Array{language, title}));
    const auto signature = sha256_hex(canonical_bytes(profile));
    json::Array baseline;
    if (checkpoint.str("profile") == signature) {
        const auto* history = checkpoint.find("counts");
        if (!history || !history->is_array() || history->size() > static_cast<size_t>(plan.baseline_windows) ||
            !std::all_of(history->as_array().begin(), history->as_array().end(), [&](const auto& row) {
                return row.is_array() && row.size() == plan.pages.size() &&
                       std::all_of(row.as_array().begin(), row.as_array().end(),
                                   [](const auto& count) { return count.is_int() && count.as_int() >= 0; });
            })) {
            run.refuse(endpoint, "pageviews_checkpoint_invalid");
            return;
        }
        baseline = history->as_array();
    }
    const auto stop = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    PageviewBody reader(plan, stop);
    const int polls =
        engine_.options_.page_namespace.empty() ? 1 : plan.baseline_windows + 1 - static_cast<int>(baseline.size());
    for (int poll = 0; poll < polls && !stop(); ++poll) {
        if (static_cast<double>(*hour + 3600) > engine_.pacer_.now()) return;
        const auto url = pageview_dump_url(endpoint, *hour);
        const auto got = engine_.get(run, site, url, {{"Accept-Encoding", "identity"}}, false, nullptr, 0, &reader);
        if (!got.ok || stop()) return;
        auto digest = std::string{};
        try {
            if (got.response.status == 200 && !got.response.truncated) digest = reader.finish();
        } catch (const std::invalid_argument&) {
            // Invalid coverage leaves the checkpoint available for another poll.
        }
        if (digest.empty()) {
            run.refuse(url, "pageviews_incomplete",
                       "expected a complete hourly gzip dump within the configured limits");
            return;
        }
        auto page = first_alert_pageview_events(recipe, *hour, reader.counts(), baseline);
        std::erase_if(page.events, [&](const auto& event) { return !first_alert_selected(recipe, event); });
        std::vector<std::optional<SeenItem>> known;
        for (const auto& event : page.events)
            known.push_back(engine_.state_.item(watch, event.item_id));
        if (engine_.state_.item_count(watch) + std::count(known.begin(), known.end(), std::nullopt) >
            recipe.max_history) {
            run.refuse(url, "first_alert_history_bound", "event history would exceed the configured bound");
            return;
        }
        const RawBody raw{std::move(digest), got.response.content_type(), "", run.spec.record_source};
        if (!page.events.empty()) {
            if (stop()) return;
            auto working = json::Value::object();
            working.set("next_hour", pageview_hour_iso(*hour));
            working.set("profile", signature);
            working.set("counts", json::Value(baseline));
            working.set("publishing", run.spec.digest);
            engine_.state_.control_set("first_alert_pageviews", watch, json::dump(working));
        }
        for (size_t i = 0; i < page.events.size(); ++i) {
            if (stop()) return;
            auto& event = page.events[i];
            Extracted data{event.title, event.published,        "", std::move(event.body), event.language,
                           "declared",  std::move(event.links), {}, "first_alert_http"};
            engine_.emit_extracted(run, site, event.item_id, known[i], false, event.url, "", got, std::move(data), raw,
                                   "", &event);
        }
        if (baseline.size() == static_cast<size_t>(plan.baseline_windows)) baseline.erase(baseline.begin());
        auto totals = json::Value::array();
        for (const auto count : reader.counts())
            totals.push(count);
        baseline.push_back(std::move(totals));
        *hour += 3600;
        auto next = json::Value::object();
        next.set("next_hour", pageview_hour_iso(*hour));
        next.set("profile", signature);
        next.set("counts", json::Value(baseline));
        // Every selected alert and its version have been staged before moving the hour.
        engine_.state_.control_set("first_alert_pageviews", watch, json::dump(next));
        run.count(site, "pageview_hours");
    }
}

}  // namespace ghn
