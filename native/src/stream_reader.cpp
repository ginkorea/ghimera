#include "compat/streams.hpp"
#include "source_readers.hpp"

#include <algorithm>
#include <climits>

#include "api.hpp"
#include "atproto_stream.hpp"
#include "run_context.hpp"

namespace ghn {

void SourceReaders::emit_atproto_stream(Run& run, const Site& site, const Seed& seed) {
    const auto& recipe = *seed.atproto_stream;
    const auto& spec = run.spec;
    const auto host = url_host(seed.url);
    const auto state_watch = atproto_state_watch(spec, site);
    const bool bounded = !engine_.options_.page_namespace.empty();
    const auto item_limit = engine_.options_.partition_delivery_room
                                ? std::min(site.max_items_per_run, engine_.options_.partition_delivery_room(site))
                                : site.max_items_per_run;
    if (item_limit <= 0) {
        run.refuse(seed.url, "jetstream_daily_cap");
        return;
    }
    Got got;
    got.gate = engine_.decisions_.gate(spec.record_source, host, site.terms_decision);
    got.declared_ua = true;
    const auto profile_host = url_host(recipe.profile_url);
    const auto profile_gate = engine_.decisions_.gate(spec.record_source, profile_host, recipe.profile_terms_decision);
    auto allowed = [&](const Gate& gate, const std::string& url) {
        if (!gate.ok)
            run.refuse(url, gate.code, gate.detail);
        else if (!gate.api_terms)
            run.refuse(url, "api_terms_required");
        return gate.ok && gate.api_terms;
    };
    if (!allowed(got.gate, seed.url) || !allowed(profile_gate, recipe.profile_url)) return;
    if (!engine_.transport_.text_streams()) {
        run.refuse(seed.url, "text_stream_unavailable");
        return;
    }

    // These are public API requests. Use the existing no-redirect/no-record API path without
    // credentials or units. Only admitted post messages enter the outbox and optional raw store.
    Seed profile_endpoint;
    profile_endpoint.url = recipe.profile_url;
    profile_endpoint.api.emplace().cursor_parameter = "actor";
    std::map<std::string, json::Value> profiles;
    auto read_profile = [&](const std::string& actor, bool refresh = false) -> const json::Value& {
        if (auto known = profiles.find(actor); !refresh && known != profiles.end()) return known->second;
        Response response;
        if (!engine_.paced(run, site, api_url(profile_endpoint, actor), {}, response, nullptr, profile_gate, true,
                           nullptr, nullptr, 0, &profile_endpoint))
            throw FetchError("AppView request deferred");
        switch (response.status) {
        case 400:
        case 401:
        case 403:
        case 404:
        case 410:
            run.count(site, "jetstream_profiles_gone", 1);
            return profiles.insert_or_assign(actor, json::Value()).first->second;
        case 200:
            break;
        default:
            throw FetchError("AppView profile unavailable");
        }
        if (response.truncated) throw FetchError("AppView profile exceeded the byte limit");
        const auto profile = json::parse(response.body);
        if (!atproto_did(profile.str("did")) || (atproto_did(actor) && profile.str("did") != actor))
            throw FetchError("AppView returned an invalid profile identity");
        auto cached = json::Value::object();
        for (const auto* name : {"did", "handle", "followersCount", "followsCount", "postsCount"})
            if (const auto* value = profile.find(name)) cached.set(name, *value);
        return profiles.insert_or_assign(actor, std::move(cached)).first->second;
    };

    const auto scope = atproto_scope(state_watch, site.site_id, seed);
    const auto saved = engine_.state_.control_get("jetstream_cursor", scope);
    int64_t cursor =
        std::max<int64_t>(0, static_cast<int64_t>((engine_.pacer_.now() - recipe.lookback_seconds) * 1000000));
    std::set<std::string> at_cursor;
    if (saved) {
        const auto position = json::parse(*saved);
        cursor = position.integer("time_us", -1);
        const auto* digests = position.find("events");
        if (cursor < 0 || !digests || !digests->is_array()) throw FetchError("invalid Jetstream checkpoint");
        for (const auto& digest : digests->as_array())
            at_cursor.insert(digest.as_string());
    }
    bool dirty = !saved;
    auto persist = [&] {
        json::Value position = json::Value::object();
        position.set("time_us", static_cast<long long>(cursor));
        json::Array digests;
        for (const auto& digest : at_cursor)
            digests.push_back(digest);
        position.set("events", std::move(digests));
        engine_.state_.control_set("jetstream_cursor", scope, json::dump(position));
    };
    auto advance = [&](int64_t position, const std::string& digest) {
        if (position > cursor) {
            cursor = position;
            at_cursor.clear();
        }
        if (position < cursor) return;
        if (at_cursor.size() >= 10000) throw FetchError("too many Jetstream messages share one timestamp");
        at_cursor.insert(digest);
        dirty = true;
    };
    try {
        std::set<std::string> dids;
        for (const auto& actor : recipe.actors) {
            if (atproto_did(actor))
                dids.insert(actor);
            else if (const auto& profile = read_profile(actor); !profile.is_null())
                dids.insert(profile.str("did"));
        }
        if (dids.empty() && !recipe.actors.empty()) {
            run.refuse(seed.url, "jetstream_watchlist_unresolved");
            return;
        }
        {
            // A successful check belongs to this exact endpoint and terms decision in this run.
            // Each shard still opens its own paced WebSocket with a guarded public address.
            auto& check = run.atproto_stream_preflight(seed.url, got.gate.decision->id);
            std::lock_guard<std::mutex> lock(check.mu);
            if (!check.accepted) {
                Seed endpoint;
                endpoint.url = seed.url;
                endpoint.api.emplace();
                Response preflight;
                if (!engine_.paced(run, site, seed.url, {}, preflight, nullptr, got.gate, true, nullptr, nullptr, 0,
                                   &endpoint))
                    return;
                if (preflight.status != 200 && preflight.status != 400 && preflight.status != 426) {
                    run.refuse(seed.url, "jetstream_preflight_refused", "HTTP " + std::to_string(preflight.status));
                    return;
                }
                check.accepted = true;
            }
        }
        if (dirty) {
            persist();
            dirty = false;
        }
        StreamRequest request;
        request.url = atproto_subscription(seed.url, {dids.begin(), dids.end()}, std::max<int64_t>(0, cursor - 1));
        request.connect_seconds = spec.timeout_seconds;
        request.duration_seconds = recipe.duration_seconds;
        request.idle_seconds = recipe.idle_seconds;
        request.max_message_bytes = std::min<size_t>(spec.max_body_bytes, 256 * 1024);
        request.request_time = engine_.options_.request_time;
        request.cancelled = engine_.options_.cancelled;
        Pace pace = spec.pace;
        if (got.gate.decision && got.gate.decision->max_rate > 0) {
            pace.min_delay = std::max(pace.min_delay, 1.0 / got.gate.decision->max_rate);
            pace.max_delay = std::max(pace.max_delay, pace.min_delay);
        }
        StreamOpen opened;
        {
            Pacer::Slot slot(engine_.pacer_, host, pace, engine_.options_.cancelled);
            run.add(host, "requests");
            opened = engine_.transport_.open_text_stream(request);
        }
        if (opened.status) run.put(host, "last_status", opened.status);
        if (!opened.connection) {
            if (std::find(pace.throttle_statuses.begin(), pace.throttle_statuses.end(), opened.status) !=
                pace.throttle_statuses.end()) {
                engine_.pacer_.throttled(host, pace, 0, opened.retry_after);
                run.add(host, "throttled");
            } else if (opened.status == 401 || opened.status == 403 || opened.status == 451) {
                engine_.pacer_.blocked(host, pace, "http_" + std::to_string(opened.status), opened.status);
            }
            if (opened.status)
                run.refuse(seed.url, "jetstream_upgrade_refused", "HTTP " + std::to_string(opened.status));
            return;
        }
        std::vector<Regex> patterns;
        for (const auto& pattern : recipe.body_patterns)
            patterns.emplace_back(pattern);
        int emitted = 0, processed = 0;
        const auto floor = cursor;
        auto bytes_left = spec.max_body_bytes;
        std::set<std::string> received;
        while (emitted < item_limit && processed < recipe.events_per_run) {
            const auto message = opened.connection->next();
            if (!message) break;
            if (bounded && (bytes_left -= static_cast<long long>(message->size())) < 0) {
                run.refuse(seed.url, "jetstream_byte_limit");
                break;
            }
            const std::string bytes(*message);
            json::Value event;
            try {
                event = json::parse(bytes);
            } catch (const std::runtime_error&) {
                ++processed;
                run.count(site, "jetstream_malformed_events", 1);
                continue;
            }
            const auto position = event.integer("time_us", -1);
            if (position < 0) {
                ++processed;
                run.count(site, "jetstream_malformed_events", 1);
                continue;
            }
            ++processed;
            const auto hash = sha256_hex(bytes);
            if (position < floor || (position == cursor && at_cursor.contains(hash)) || !received.insert(hash).second) {
                run.count(site, "jetstream_overlap", 1);
                continue;
            }
            if (position < cursor) run.count(site, "jetstream_late", 1);
            const auto did = event.str("did");
            std::optional<EventRecord> item;
            try {
                if (dids.empty() || dids.contains(did)) item = atproto_post(event, recipe, patterns);
            } catch (const std::invalid_argument&) {
                run.count(site, "jetstream_malformed_events", 1);
            }
            if (item && item->withdrawn &&
                !engine_.state_.item(state_watch, compat::streams::item_key + item->item_id)) {
                // A delete has no original body to evaluate against language or topic filters.
                run.count(site, "jetstream_unknown_withdrawal", 1);
                item.reset();
            }
            if (!item) {
                advance(position, hash);
                continue;
            }
            const bool needs_handle = !recipe.actors.empty() &&
                                      std::find(recipe.actors.begin(), recipe.actors.end(), did) == recipe.actors.end();
            const auto& profile = read_profile(did, needs_handle);
            const auto resolved_handle = ascii_lower(profile.str("handle"));
            if (profile.is_null() || (needs_handle && std::find(recipe.actors.begin(), recipe.actors.end(),
                                                                resolved_handle) == recipe.actors.end())) {
                advance(position, hash);
                continue;
            }
            if (engine_.options_.cancelled && engine_.options_.cancelled()) break;
            if (!item->withdrawn) atproto_profile(*item, profile);
            got.response = {};
            got.response.url = item->url;
            got.response.final_url = item->url;
            got.response.status = 101;
            got.response.headers["content-type"] = "application/json";
            got.response.body = bytes;
            RawBody raw{hash, "application/json", bytes, spec.record_source};
            Extracted extracted{item->title,
                                item->published,
                                "",
                                item->body,
                                item->language.empty() ? "und" : item->language,
                                item->language.empty() ? "undetermined" : "declared",
                                std::move(item->links),
                                {},
                                "jetstream"};
            const auto key = compat::streams::item_key + item->item_id;
            const auto known = engine_.state_.item(state_watch, key);
            if (engine_.emit_extracted(run, site, key, known, true, item->url, "", got, std::move(extracted), raw,
                                       "utf-8", &*item, nullptr, nullptr, [&] {
                                           advance(position, hash);
                                           persist();
                                       })) {
                ++emitted;
                if (!engine_.options_.stage_items) {
                    std::lock_guard<std::mutex> lock(run.mu);
                    run.raw.push_back(std::move(raw));
                }
                if (engine_.options_.on_items && engine_.options_.stage_items && emitted % 200 == 0) engine_.flush(run);
            }
            dirty = false;
        }
        run.count(site, "jetstream_events", processed);
    } catch (const HostUnavailable& error) {
        run.refuse(seed.url, "jetstream_deferred", error.reason());
    } catch (const FetchError& error) {
        run.refuse(seed.url, "jetstream_incomplete", error.what());
    } catch (const std::exception&) {
        // A wire or destination error leaves the last successful outbox commit authoritative.
        run.refuse(seed.url, "jetstream_incomplete", "stream processing interrupted");
        return;
    }
    if (dirty) persist();
}

}  // namespace ghn
