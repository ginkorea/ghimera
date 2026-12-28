#include "compat/posts.hpp"
#include "comments.hpp"

#include <algorithm>
#include <climits>

#include "owner_post_comments.hpp"
#include "revisit.hpp"
#include "rx.hpp"
#include "run_context.hpp"

namespace ghn {

void Comments::schedule_owner_post_comments(const Run& run, const Site& site, const std::string& article,
                                            const OwnerPostLead& origin, const json::Value& community) {
    auto lead = origin;
    const auto& kind = site.owner_post->kind;
    if (kind == "cafe") lead.club = community.str("id");
    const auto now = engine_.pacer_.now();
    auto thread = json::Value::object();
    thread.set("lead", lead.saved());
    thread.set("community", community);
    thread.set("started_at", now);
    engine_.state_.queue_owner_post_thread(run.spec.watch_id + ":" + site.owner_post->scope(), article, now,
                                           json::dump(thread));
}

void Comments::emit_owner_post_comments(Run& run, const Site& site) {
    const auto& recipe = *site.owner_post;
    const auto& plan = *recipe.comments;
    const auto& watch = run.spec.watch_id;
    const auto scope = watch + ":" + recipe.scope();
    int pages_left = plan.pages_per_run;
    int items_left =
        std::min(plan.items_per_run, engine_.options_.primary_delivery_room ? engine_.options_.primary_delivery_room()
                                                                            : plan.items_per_run);
    const auto stopped = [&] { return engine_.options_.cancelled && engine_.options_.cancelled(); };
    if (plan.backfill_seconds && items_left > 0 && !stopped()) {
        const Regex lead_pattern(recipe.lead_pattern);
        for (const auto& [article, url] : engine_.state_.owner_post_comment_candidates(
                 watch, recipe.scope(), engine_.pacer_.now() - plan.backfill_seconds, plan.visits_per_run)) {
            const auto key = engine_.state_.control_get(compat::posts::occurrence_by_watch + watch, article);
            const auto parts = split(article, '/');
            const auto legacy = key ? split(*key, ':') : std::vector<std::string>{};
            if (parts.size() != 3 || parts[0] != recipe.scope()) continue;
            OwnerPostLead lead;
            lead.post = parts[2];
            lead.owner = parts[1];
            if (recipe.kind == "cafe") {
                lead.club = parts[1];
                if (legacy.size() != 2) continue;
                lead.owner = legacy[1].substr(0, legacy[1].find('/'));
            }
            if (const auto match = lead_pattern.search(url); match && match->named("post") == lead.post)
                lead.owner = match->named("owner").value_or(lead.owner);
            lead.route = recipe.pages() || recipe.kind == "news" ? "section" : recipe.kind == "cafe" ? "search" : "rss";
            if (!owner_post_lead(lead.saved())) continue;
            auto community = json::Value::object();
            community.set("id", parts[1]);
            community.set("kind", recipe.pages() || recipe.kind == "blog" ? "page"
                                  : recipe.kind == "cafe"                 ? "group"
                                                                          : "outlet");
            if (key)
                if (const auto ack = engine_.state_.control_get(compat::posts::delivery_by_watch + watch,
                                                                compat::posts::item_key + *key)) {
                    const auto record = json::parse(*ack);
                    if (const auto* held = record.find("community")) community = *held;
                }
            schedule_owner_post_comments(run, site, article, lead, community);
        }
    }
    const auto due_threads = engine_.state_.due_owner_post_threads(scope, engine_.pacer_.now(), plan.visits_per_run);
    for (const auto& [due, article] : due_threads) {
        if (items_left <= 0 || stopped()) break;
        auto thread = json::parse(engine_.state_.owner_post_thread(scope, article));
        const auto lead = owner_post_lead(*thread.find("lead"));
        if (!lead) {
            run.count(site, recipe.diagnostic("comment_invalid_visit"));
            engine_.state_.finish_owner_post_thread(scope, article);
            continue;
        }
        if (thread.str("recipe") != run.spec.digest) {
            thread.erase("progress");
            thread.set("recipe", run.spec.digest);
        }
        if (!thread.has("progress")) {
            auto progress = json::Value::object();
            progress.set("top_cursor", plan.first);
            progress.set("parents", json::Value::array());
            progress.set("history", json::Value::array());
            progress.set("reply_history", json::Value::array());
            thread.set("progress", std::move(progress));
        }
        auto& progress = *thread.find("progress");
        auto save = [&](double next_due) {
            engine_.state_.save_owner_post_thread(scope, article, next_due, json::dump(thread));
        };
        auto finish_visit = [&] {
            const auto revisit = static_cast<size_t>(thread.integer("revisit"));
            const auto due_at =
                Revisit(plan.revisit_after_seconds).next(thread.find("started_at")->as_number(), revisit);
            if (!due_at)
                engine_.state_.finish_owner_post_thread(scope, article);
            else {
                const auto next_due = std::max(engine_.pacer_.now() + 1, *due_at);
                thread.set("revisit", revisit + 1);
                thread.erase("progress");
                save(next_due);
            }
            run.count(site, recipe.diagnostic("comment_visits"));
        };
        while (items_left > 0 && !stopped()) {
            const bool replying = progress.find("parents")->size() != 0;
            if (!replying && progress.has("top_done")) {
                finish_visit();
                break;
            }
            const auto parent = replying ? progress.find("parents")->as_array().front().as_string() : "";
            const auto cursor = progress.str(replying ? "reply_cursor" : "top_cursor", plan.first);
            const auto url = owner_post_comment_url(plan, *lead, parent, cursor);
            auto* checkpoint = progress.find("page");
            Got got;
            double fetched_at = engine_.pacer_.now();
            if (checkpoint) {
                auto& response = got.response;
                response.url = url;
                response.final_url = checkpoint->str("final_url");
                const auto host = public_http_host(response.final_url);
                if (site.allows(host))
                    got.gate = engine_.decisions_.gate(run.spec.record_source, host, site.terms_decision);
                const bool was_overridden = checkpoint->find("overridden")->as_bool();
                if (!got.gate.ok || !got.gate.decision || got.gate.decision->id != checkpoint->str("decision") ||
                    (was_overridden && (!got.gate.robots_override || !engine_.options_.allow_robots_override))) {
                    progress.erase("page");
                    checkpoint = nullptr;
                    save(due);
                } else {
                    response.status = 200;
                    response.body = checkpoint->str("body");
                    response.headers["content-type"] = checkpoint->str("mime");
                    got.overridden = was_overridden;
                    fetched_at = checkpoint->find("fetched_at")->as_number();
                }
            }
            if (!checkpoint) {
                if (pages_left <= 0) break;
                --pages_left;
                got = engine_.get(run, site, url, {}, false, nullptr, plan.max_page_bytes);
                if (!got.ok) {
                    run.count(site, recipe.diagnostic("comment_deferred"));
                    save(engine_.pacer_.now() + 60);
                    break;
                }
                const auto& response = got.response;
                if (response.status == 404 || response.status == 410) {
                    if (!replying) {
                        finish_visit();
                        break;
                    }
                    auto& parents = progress.find("parents")->as_array();
                    parents.erase(parents.begin());
                    progress.erase("reply_cursor");
                    progress.find("reply_history")->as_array().clear();
                    save(due);
                    continue;
                }
                if (response.status != 200 || response.truncated || utf8_sanitize(response.body) != response.body) {
                    run.refuse(url, recipe.diagnostic("comment_page_unavailable"),
                               "unexpected HTTP status, truncation, or encoding");
                    save(engine_.pacer_.now() + 60);
                    break;
                }
                fetched_at = engine_.pacer_.now();
                auto page = json::Value::object();
                page.set("body", response.body);
                page.set("final_url", response.final_url);
                page.set("mime", response.content_type());
                page.set("decision", got.gate.decision->id);
                page.set("overridden", got.overridden);
                page.set("fetched_at", fetched_at);
                page.set("row", 0);
                progress.set("page", std::move(page));
                checkpoint = progress.find("page");
                save(due);
            }
            OwnerPostCommentPage page;
            try {
                page = owner_post_comment_page(got.response.body, recipe, *lead, article, parent, cursor,
                                               *thread.find("community"));
            } catch (const std::exception&) {
                progress.erase("page");
                run.refuse(url, recipe.diagnostic("comment_page_unreadable"),
                           "response does not match the configured comment fields");
                save(engine_.pacer_.now() + 60);
                break;
            }
            const auto& response = got.response;
            RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
            auto offset = static_cast<size_t>(checkpoint->integer("row"));
            Batch batch{engine_, run, site, got, raw, items_left};
            offset = batch.consume(offset, page.items.size(), Batch::Limit::stop, [&](size_t row) {
                auto& item = page.items[row];
                item.event.fetched_at = fetched_at;
                const auto key = compat::posts::comment_key + item.event.item_id;
                batch.keep(key, engine_.state_.item(watch, key), true, item.event.url, std::move(item.content),
                           item.event);
                return true;
            });
            batch.finish(true);
            if (offset < page.items.size()) {
                checkpoint->set("row", offset);
                save(due);
                run.count(site, recipe.diagnostic("comment_pending"));
                break;
            }
            auto& history = progress.find(replying ? "reply_history" : "history")->as_array();
            history.emplace_back(sha256_hex(cursor));
            const auto next_digest = sha256_hex(page.next);
            if (history.size() >= 10000 ||
                (!page.next.empty() && std::any_of(history.begin(), history.end(), [&](const auto& token) {
                    return token.as_string() == next_digest;
                }))) {
                run.refuse(url, recipe.diagnostic("comment_cursor_stalled"), "repeated or overlong pagination");
                page.next.clear();
            }
            if (replying) {
                if (page.next.empty()) {
                    auto& parents = progress.find("parents")->as_array();
                    parents.erase(parents.begin());
                    progress.erase("reply_cursor");
                    progress.find("reply_history")->as_array().clear();
                } else
                    progress.set("reply_cursor", page.next);
            } else {
                if (page.next.empty())
                    progress.set("top_done", true);
                else
                    progress.set("top_cursor", page.next);
                for (const auto& id : page.parents)
                    progress.find("parents")->as_array().emplace_back(id);
            }
            progress.erase("page");
            save(due);
            run.count(site, recipe.diagnostic("comment_pages"));
        }
    }
}

}  // namespace ghn
