#include "compat/video.hpp"
#include "comments.hpp"

#include <algorithm>
#include <climits>

#include "api.hpp"
#include "record_shapes.hpp"
#include "video_channel.hpp"
#include "run_context.hpp"

namespace ghn {

void Comments::finish(Run& run) {
    for (const auto& site : run.spec.sites) {
        if (std::none_of(site.seeds.begin(), site.seeds.end(),
                         [](const Seed& s) { return s.video_channel.has_value(); }))
            continue;
        emit_video_comments(run);
        if (engine_.options_.on_items) engine_.flush(run);
        break;
    }
}

void Comments::schedule_video_comments(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                                       const EventRecord& item, bool known) {
    if (!recipe.comments) return;
    auto visit = video_comment_schedule(*recipe.comments, item, engine_.pacer_.now(), known,
                                        !engine_.options_.page_namespace.empty());
    if (visit.is_null()) return;
    const auto scope = video_comment_scope(run.spec, site, recipe);
    engine_.state_.queue_video_visit(scope, item.item_id, visit.find("times")->as_array().front().as_number(),
                                     json::dump(visit));
}

void Comments::emit_video_comments(Run& run) {
    if ((engine_.options_.cancelled && engine_.options_.cancelled())) return;
    struct Route {
        const Site& site;
        const VideoChannelRecipe& recipe;
        std::string scope;
        int emitted = 0;
        bool deferred = false;
    };
    struct Due {
        size_t route;
        double due;
        std::string video;
    };
    std::vector<Route> routes;
    std::vector<Due> visits;
    const double now = engine_.pacer_.now();
    for (const auto& site : run.spec.sites) {
        for (const auto& seed : site.seeds) {
            if (!seed.video_channel || !seed.video_channel->comments) continue;
            const auto& recipe = *seed.video_channel;
            auto scope = video_comment_scope(run.spec, site, recipe);
            auto ready = engine_.state_.due_video_visits(scope, now, recipe.comments->videos_per_run);
            if (ready.empty()) continue;
            for (auto& [due, video] : ready)
                visits.push_back({routes.size(), due, std::move(video)});
            routes.push_back({site, recipe, std::move(scope)});
        }
    }
    std::sort(visits.begin(), visits.end(), [&](const Due& a, const Due& b) {
        const auto priority_a = routes[a.route].recipe.comments->priority;
        const auto priority_b = routes[b.route].recipe.comments->priority;
        if (priority_a != priority_b) return priority_a;
        return std::tie(a.due, a.video) < std::tie(b.due, b.video);
    });
    if (visits.empty()) return;
    int delivery_room = engine_.options_.comment_delivery_room ? engine_.options_.comment_delivery_room() : INT_MAX;
    for (const auto& visit : visits) {
        if (engine_.options_.cancelled && engine_.options_.cancelled()) break;
        auto& route = routes[visit.route];
        const auto& plan = *route.recipe.comments;
        if (route.deferred || route.emitted >= plan.items_per_run) continue;
        const int remaining = std::min(plan.items_per_run - route.emitted, delivery_room);
        if (!remaining) {
            run.count(route.site, compat::video::comment_delivery_deferred);
            break;
        }
        const auto before = route.emitted;
        try {
            route.deferred = !visit_video_comments(run, route.site, route.recipe, route.scope, visit.video,
                                                   route.emitted, route.emitted + remaining);
        } catch (const std::exception& e) {
            run.refuse(plan.threads_url, compat::video::comments_failed, e.what());
            route.deferred = true;
        }
        delivery_room -= route.emitted - before;
    }
}

bool Comments::visit_video_comments(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                                    const std::string& scope, const std::string& video, int& emitted, int limit) {
    const auto& plan = *recipe.comments;
    const auto& spec = run.spec;
    auto visit = json::parse(engine_.state_.video_visit(scope, video));
    auto& schedule = visit.find("times")->as_array();
    auto& progress = *visit.find("progress");
    if (progress.str("recipe") != spec.digest) {
        progress = json::Value::object();
        progress.set("recipe", spec.digest);
        progress.set("parents", json::Value::array());
    }
    auto save = [&](double due) { engine_.state_.save_video_visit(scope, video, due, json::dump(visit)); };
    bool finished = false, closed = false;
    while (emitted < limit && !(engine_.options_.cancelled && engine_.options_.cancelled())) {
        // Extra pages of replies belong to the current thread page and precede the next one.
        const bool replies =
            progress.find("parents")->size() && progress.integer("reply_pages") < plan.reply_pages_per_visit;
        if (!replies && progress.integer("thread_pages") > 0 &&
            (progress.str("thread_cursor").empty() || progress.integer("thread_pages") >= plan.pages_per_visit)) {
            finished = true;
            break;
        }
        const std::string parent = replies ? progress.find("parents")->as_array().front().as_string() : "";
        const char* cursor_field = replies ? "reply_cursor" : "thread_cursor";
        const char* pages_field = replies ? "reply_pages" : "thread_pages";
        const auto cursor = progress.str(cursor_field);
        Seed endpoint;
        endpoint.url = replies ? plan.replies_url : plan.threads_url;
        endpoint.api = plan.api;
        const auto host = url_host(endpoint.url);
        Got got;
        got.gate = engine_.decisions_.gate(spec.record_source, host, plan.terms_decision);
        if (!got.gate.ok || !got.gate.api_terms) {
            run.refuse(endpoint.url, got.gate.ok ? "api_terms_required" : got.gate.code, got.gate.detail);
            return false;
        }
        auto& response = got.response;
        const bool saved = progress.has("body");
        if (saved) {
            response.status = 200;
            response.body = progress.str("body");
        } else {
            const auto credential = api_credential(plan.api);
            if (!credential) {
                run.refuse(endpoint.url, "api_credential_unavailable");
                return false;
            }
            auto query = endpoint;
            query.url += replies ? "?part=snippet&parentId=" + parent
                                 : "?part=snippet%2Creplies&videoId=" + video + "&order=time";
            query.url += "&maxResults=100&textFormat=plainText";
            if (!engine_.paced(run, site, api_url(query, cursor), credential->headers, response, nullptr, got.gate,
                               true, nullptr, nullptr, 0, &endpoint))
                return false;
            if (!cursor.empty() && api_cursor_expired(plan.api, response.status, response.body)) {
                progress.erase(cursor_field);
                if (!replies) progress.set(pages_field, 0);
                save(engine_.pacer_.now() + 60);
                run.refuse(endpoint.url, "api_cursor_reset", "the provider expired a video comment cursor");
                return true;
            }
            if (response.status != 200 || response.truncated) {
                bool missing = response.status == 404;
                if (response.status == 403 && !response.truncated) {
                    try {
                        const auto document = json::parse(response.body);
                        for (const auto* reason : record_fields(document, "error.errors[].reason", false))
                            if (reason->is_string() && reason->as_string() == "commentsDisabled") missing = true;
                    } catch (const std::exception&) {
                    }
                }
                run.refuse(endpoint.url, missing ? compat::video::comments_unavailable : "api_page_unavailable",
                           response.truncated ? "response exceeded the byte limit"
                                              : "HTTP " + std::to_string(response.status));
                if (missing && replies) {
                    auto& parents = progress.find("parents")->as_array();
                    parents.erase(parents.begin());
                    progress.erase(cursor_field);
                    progress.set(pages_field, progress.integer(pages_field) + 1);
                    save(schedule.front().as_number());
                    continue;
                }
                if (missing) {
                    finished = closed = true;
                    break;
                }
                save(engine_.pacer_.now() + 900);
                return true;
            }
            if (response.body.find(credential->secret) != std::string::npos ||
                utf8_sanitize(response.body) != response.body) {
                run.refuse(endpoint.url, "api_response_refused", "video comment response cannot be retained");
                save(engine_.pacer_.now() + 900);
                return true;
            }
        }
        response.url = response.final_url = endpoint.url;
        response.headers.clear();
        response.headers["content-type"] = "application/json";
        VideoCommentPage page;
        try {
            page = video_comment_page(json::parse(response.body), recipe, video, visit.str("channel_name"), parent);
        } catch (const std::exception&) {
            run.refuse(endpoint.url, "api_page_unreadable", "video comment response has an invalid shape");
            save(engine_.pacer_.now() + 900);
            return true;
        }
        if (!saved) {
            progress.set("body", response.body);
            progress.set("fetched_at", engine_.pacer_.now());
            save(schedule.front().as_number());
        }
        const RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
        size_t offset = static_cast<size_t>(progress.integer("row"));
        int remaining = limit - emitted;
        Batch batch{engine_, run, site, got, raw, remaining, &emitted};
        offset = batch.consume(offset, page.items.size(), Batch::Limit::stop, [&](size_t row) {
            auto& item = page.items[row];
            item.fetched_at = progress.find("fetched_at")->as_number();
            const auto key = compat::video::comment_key + item.item_id;
            Extracted extracted{
                "", item.published,         "", std::move(item.body), "und", "undetermined", std::move(item.links),
                {}, compat::video::comments};
            batch.keep(key, engine_.state_.item(spec.watch_id, key), true, item.url, std::move(extracted), item);
            return true;
        });
        batch.finish();
        if (offset < page.items.size()) {
            progress.set("row", offset);
            save(schedule.front().as_number());
            run.count(site, compat::video::comments_pending, static_cast<int>(page.items.size() - offset));
            return false;
        }
        if (page.next == cursor) page.next.clear();
        progress.set(cursor_field, page.next);
        progress.set(pages_field, progress.integer(pages_field) + 1);
        auto& parents = progress.find("parents")->as_array();
        if (replies) {
            if (page.next.empty()) parents.erase(parents.begin());
        } else {
            parents.clear();
            for (const auto& id : page.incomplete_parents)
                parents.emplace_back(id);
        }
        progress.erase("body");
        progress.erase("fetched_at");
        progress.erase("row");
        save(schedule.front().as_number());
        run.count(site, compat::video::comment_pages);
    }
    if (finished) {
        if (closed)
            schedule.clear();
        else
            schedule.erase(schedule.begin());
        progress = json::Value::object();
        if (schedule.empty()) {
            engine_.state_.save_video_visit(scope, video, -1, "{}");
        } else {
            save(schedule.front().as_number());
        }
        run.count(site, compat::video::comment_visits);
    }
    return true;
}

}  // namespace ghn
