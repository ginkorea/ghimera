#include "compat/posts.hpp"
#include "source_readers.hpp"

#include <algorithm>
#include <climits>

#include "comments.hpp"
#include "owner_post.hpp"
#include "rx.hpp"
#include "run_context.hpp"

namespace ghn {

void SourceReaders::emit_owner_post(Run& run, const Site& site) {
    const auto& recipe = *site.owner_post;
    const auto& watch = run.spec.watch_id;
    const auto scope = watch + ":" + recipe.kind;
    const auto seen_scope = compat::posts::seen_by_scope + scope;
    const auto search_scope = compat::posts::search_by_scope + scope;
    const auto start_scope = compat::posts::discovery_by_scope + scope;
    const auto stopped = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    const auto active = [&](const std::string& key) {
        if (engine_.state_.item(watch, compat::posts::item_key + key)) return false;
        const auto last = engine_.state_.control_get(seen_scope, key);
        return !last || std::stod(*last) <= engine_.pacer_.now();
    };
    const auto retire = [&](const std::string& key) {
        engine_.state_.control_set(
            seen_scope, key, std::to_string(owner_post_seen_until(engine_.pacer_.now(), recipe.seen_retention_days)));
        engine_.state_.finish_owner_post_lead(scope, key);
    };
    const auto fail = [&](const std::string& key) {
        engine_.state_.transaction([&] {
            if (engine_.state_.fail_owner_post_lead(scope, key, recipe.max_attempts)) {
                retire(key);
                run.count(site, compat::posts::abandoned);
            }
        });
    };
    int remaining = engine_.options_.primary_delivery_room
                        ? std::min(site.max_items_per_run, engine_.options_.primary_delivery_room())
                        : site.max_items_per_run;
    if (remaining <= 0) {
        run.count(site, compat::posts::delivery_deferred);
        return;
    }
    const auto reserve_article = [&] {
        if (!run.spec.owner_post_max_items) return true;
        std::lock_guard<std::mutex> lock(run.owner_post_budget_mu);
        if (run.owner_post_attempts < 0) {
            run.owner_post_attempts = 0;
            if (engine_.options_.resumable_run) {
                if (const auto saved = engine_.state_.control_get(compat::posts::run, watch)) {
                    const auto checkpoint = json::parse(*saved);
                    if (checkpoint.str("run_id") == run.run_id)
                        run.owner_post_attempts = static_cast<int>(checkpoint.integer("used"));
                }
            }
        }
        if (run.owner_post_attempts >= run.spec.owner_post_max_items) return false;
        ++run.owner_post_attempts;
        if (engine_.options_.resumable_run) {
            auto checkpoint = json::Value::object();
            checkpoint.set("run_id", run.run_id);
            checkpoint.set("used", run.owner_post_attempts);
            engine_.state_.control_set(compat::posts::run, watch, json::dump(checkpoint));
        }
        return true;
    };

    std::vector<Seed> seeds;
    std::map<std::string, std::string> rss_owners;
    for (const auto& seed : site.seeds)
        if (recipe.rss_url.empty() || seed.kind != compat::posts::rss) seeds.push_back(seed);
    if (!recipe.rss_url.empty()) {
        engine_.state_.transaction(
            [&] { engine_.state_.watch_post_owners(scope, recipe.rss_owners, recipe.max_watch_blogs, true); });
        for (const auto& owner : engine_.state_.due_post_owners(scope, engine_.pacer_.now(), recipe.rss_per_run)) {
            OwnerPostLead lead;
            lead.owner = owner;
            Seed seed;
            seed.kind = compat::posts::rss;
            seed.url = owner_post_url(recipe.rss_url, lead);
            rss_owners.emplace(seed.url, owner);
            seeds.push_back(std::move(seed));
        }
    }

    const auto cursor = engine_.state_.control_get(start_scope, "next");
    auto start =
        std::find_if(seeds.begin(), seeds.end(), [&](const auto& seed) { return cursor && seed.url == *cursor; });
    size_t at = start == seeds.end() ? 0 : static_cast<size_t>(start - seeds.begin());
    int discovery_left = site.max_pages_per_run;
    int rss_left = recipe.rss_per_run;
    for (size_t visited = 0; visited < seeds.size() && !stopped(); ++visited) {
        const auto& seed = seeds[at];
        at = (at + 1) % seeds.size();
        const auto next_seed = seeds[at].url;
        const bool search = seed.kind == compat::posts::search;
        const auto rss = rss_owners.find(seed.url);
        const bool scheduled_rss = rss != rss_owners.end();
        auto& allowance = scheduled_rss ? rss_left : discovery_left;
        if (allowance <= 0) continue;
        const auto reschedule = [&](bool active_rss = true) {
            if (scheduled_rss)
                engine_.state_.poll_post_owner(scope, rss->second, engine_.pacer_.now() + recipe.rss_refresh_seconds,
                                               active_rss);
        };
        const auto page_key = compat::posts::item_key + scope + " " + seed.url;
        const auto page = search ? std::nullopt : engine_.state_.page(page_key);
        std::string url = seed.url;
        int count = 0;
        if (search) {
            if (auto saved = engine_.state_.control_get(search_scope, seed.url); saved && !saved->empty()) {
                auto checkpoint = json::parse(*saved);
                url = checkpoint.str("url", seed.url);
                count = static_cast<int>(checkpoint.integer("pages"));
            }
        }
        std::set<std::string> visited_urls;
        const int page_limit = search ? recipe.search_pages : 1;
        for (; count < page_limit && allowance > 0 && !stopped() && visited_urls.insert(url).second; ++count) {
            --allowance;
            Headers headers;
            if (page && page->response_url == url) {
                if (!page->etag.empty()) headers.emplace_back("If-None-Match", page->etag);
                if (!page->last_modified.empty()) headers.emplace_back("If-Modified-Since", page->last_modified);
            }
            if (!site.allows(public_http_host(url))) {
                run.refuse(seed.url, compat::posts::next_out_of_scope);
                engine_.state_.control_set(search_scope, seed.url, "");
                break;
            }
            auto got = engine_.get(run, site, url, headers);
            if (!got.ok) {
                if (!stopped()) reschedule();
                break;
            }
            const auto& response = got.response;
            const bool direct = direct_response(response, url);
            if (response.status == 304) {
                if (headers.empty() || response.truncated || !direct)
                    run.refuse(url, compat::posts::discovery_unavailable,
                               "HTTP 304 without a completed discovery page for the effective URL");
                else
                    run.count(site, compat::posts::discovery_not_modified);
                if (!stopped()) reschedule();
                break;
            }
            if (response.status != 200 || response.truncated) {
                run.refuse(url, compat::posts::discovery_unavailable,
                           response.truncated ? "response exceeded the byte limit"
                                              : "HTTP " + std::to_string(response.status));
                if (search && (response.status == 404 || response.status == 410))
                    engine_.state_.control_set(search_scope, seed.url, "");
                reschedule(response.status != 404 && response.status != 410);
                break;
            }
            try {
                const auto body = seed.kind == compat::posts::rss
                                      ? response.body
                                      : decode_body(response.body, response.header("content-type"), nullptr,
                                                    site.extraction.default_encoding);
                const auto found = owner_post_discovery(recipe, seed, body);
                std::vector<std::pair<std::string, std::string>> fresh;
                std::set<std::string> new_blogs;
                for (const auto& lead : found.leads) {
                    auto key = lead.key(recipe);
                    if (active(key)) {
                        auto payload = lead.saved();
                        payload.set("queued_day", utc_day(engine_.pacer_.now()));
                        fresh.emplace_back(std::move(key), json::dump(payload));
                    }
                    if (search && !recipe.rss_url.empty()) new_blogs.insert(lead.owner);
                }
                const bool more = search && !fresh.empty() && !found.next.empty() && found.next != url &&
                                  !visited_urls.count(found.next) && count + 1 < page_limit &&
                                  site.allows(public_http_host(found.next));
                if (search && !found.next.empty() && !site.allows(public_http_host(found.next)))
                    run.refuse(seed.url, compat::posts::next_out_of_scope);
                bool saved = false;
                engine_.state_.transaction([&] {
                    saved = engine_.state_.queue_owner_post_leads(scope, fresh);
                    if (!saved) return;
                    engine_.state_.watch_post_owners(scope, {new_blogs.begin(), new_blogs.end()},
                                                     recipe.max_watch_blogs);
                    if (search) {
                        auto checkpoint = json::Value::object();
                        checkpoint.set("url", found.next);
                        checkpoint.set("pages", count + 1);
                        engine_.state_.control_set(search_scope, seed.url, more ? json::dump(checkpoint) : "");
                    } else {
                        engine_.state_.save_page(page_key, direct ? response.header("etag") : "",
                                                 direct ? response.header("last-modified") : "",
                                                 sha256_hex(response.body), engine_.pacer_.now(), response.final_url);
                        reschedule();
                    }
                });
                run.count(site, compat::posts::discovery_pages);
                if (!saved || !more) break;
                url = found.next;
            } catch (const std::exception& e) {
                run.refuse(seed.url, compat::posts::discovery_unreadable, e.what());
                reschedule();
                break;
            }
        }
        if (!stopped()) engine_.state_.control_set(start_scope, "next", next_seed);
    }

    struct Read {
        std::string key;
        OwnerPostLead lead;
        Got got;
        std::string charset;
        OwnerPostObservation observation;
    };
    std::vector<Read> batch;
    size_t batch_bytes = 0;
    auto deliver = [&] {
        auto reactions = json::Value::object();
        if (!batch.empty() && !recipe.reactions_url.empty() && !stopped()) {
            std::vector<std::string> ids;
            for (const auto& read : batch)
                ids.push_back(owner_post_reaction_id(recipe, read.lead));
            const auto got = engine_.get(run, site, owner_post_reaction_query(recipe, ids), {});
            if (got.ok && got.response.status == 200 && !got.response.truncated) {
                try {
                    reactions = owner_post_reactions(got.response.body);
                } catch (const std::exception&) {
                    run.count(site, compat::posts::reactions_failed);
                }
            } else
                run.count(site, compat::posts::reactions_failed);
        }
        for (auto& read : batch) {
            auto& observation = read.observation;
            auto& event = observation.event;
            event.provider.set("lead_key", read.key);
            if (engine_.state_.control_get(compat::posts::occurrence_by_watch + watch, event.item_id)) {
                engine_.state_.transaction([&] { retire(read.key); });
                continue;
            }
            if (const auto* values = reactions.find(owner_post_reaction_id(recipe, read.lead))) {
                int64_t likes = 0;
                for (const auto& [key, value] : values->members())
                    if (value.is_int() && value.as_int() <= INT64_MAX - likes) likes += value.as_int();
                if (event.engagement.is_null()) event.engagement = json::Value::object();
                event.engagement.set("likes", likes);
                event.provider.set("reactions", *values);
            }
            const auto& response = read.got.response;
            RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
            const auto key = compat::posts::item_key + read.key;
            const auto linked = recipe.rss_url.empty() ? std::vector<std::string>{}
                                                       : owner_post_linked_blogs(recipe, observation.content.links);
            if (engine_.emit_extracted(
                    run, site, key, {}, false, owner_post_url(recipe.public_url, read.lead), read.lead.title, read.got,
                    std::move(observation.content), raw, read.charset, &event, nullptr, nullptr, [&] {
                        engine_.state_.control_set(compat::posts::occurrence_by_watch + watch, event.item_id, read.key);
                        engine_.state_.finish_owner_post_lead(scope, read.key);
                        engine_.state_.watch_post_owners(scope, linked, recipe.max_watch_blogs);
                        if (recipe.comments && read.got.response.status == 200)
                            Comments(engine_).schedule_owner_post_comments(run, site, event.item_id, read.lead,
                                                                           event.community);
                    })) {
                if (!engine_.options_.stage_items) {
                    std::lock_guard<std::mutex> guard(run.mu);
                    run.raw.push_back(std::move(raw));
                }
            }
        }
        if (!batch.empty() && engine_.options_.on_items && engine_.options_.stage_items) engine_.flush(run);
        batch.clear();
        batch_bytes = 0;
    };
    for (const auto& [key, payload] : engine_.state_.owner_post_leads(scope, remaining)) {
        if (stopped()) break;
        auto lead = owner_post_lead(json::parse(payload));
        if (!lead || !active(key)) {
            engine_.state_.finish_owner_post_lead(scope, key);
            continue;
        }
        if (!engine_.reserve_request_item(run.run_id, key) || !reserve_article()) break;
        if (recipe.kind == "cafe" && lead->club.empty()) {
            const auto club_key = ascii_lower(lead->owner);
            const auto cache = compat::posts::group_cache + scope;
            lead->club = engine_.state_.control_get(cache, club_key).value_or("");
            if (lead->club.empty()) {
                auto home = engine_.get(run, site, owner_post_url(recipe.cafe_home_url, *lead), {});
                if (!home.ok) continue;
                if (home.response.status == 200 && !home.response.truncated)
                    lead->club = owner_post_club_id(home.response.body);
                if (lead->club.empty()) {
                    fail(key);
                    continue;
                }
                engine_.state_.control_set(cache, club_key, lead->club);
            }
        }
        const auto url = owner_post_url(recipe.article_url, *lead);
        auto got = engine_.get(run, site, url, {});
        if (!got.ok) continue;
        const auto status = got.response.status;
        if (status == 404 || status == 410) {
            engine_.state_.transaction([&] { retire(key); });
            continue;
        }
        if (got.response.truncated || (status != 200 && !(recipe.kind == "cafe" && status == 401))) {
            fail(key);
            continue;
        }
        try {
            std::string charset;
            const auto text = decode_body(got.response.body, got.response.header("content-type"), &charset,
                                          site.extraction.default_encoding);
            auto item = owner_post_observation(recipe, *lead, text, got.response.final_url, status);
            if (!item) {
                fail(key);
                continue;
            }
            auto known = engine_.state_.control_get(compat::posts::occurrence_by_watch + watch, item->event.item_id);
            if (known && *known != key) {
                engine_.state_.transaction([&] { retire(key); });
                continue;
            }
            if (std::any_of(batch.begin(), batch.end(),
                            [&](const auto& read) { return read.observation.event.item_id == item->event.item_id; }))
                continue;
            if (batch_bytes + got.response.body.size() > 8 * 1024 * 1024 && !batch.empty()) deliver();
            batch_bytes += got.response.body.size();
            batch.push_back({key, std::move(*lead), std::move(got), std::move(charset), std::move(*item)});
            if (batch.size() >= 20) deliver();
        } catch (const std::exception& e) {
            run.refuse(url, compat::posts::article_unreadable, e.what());
            fail(key);
        }
    }
    deliver();
    if (recipe.comments) Comments(engine_).emit_owner_post_comments(run, site);
}

}  // namespace ghn
