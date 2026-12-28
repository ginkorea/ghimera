#include "ability_context.hpp"
#include "comments.hpp"

#include <algorithm>
#include <climits>

#include "page_revisits.hpp"
#include "publisher.hpp"
#include "publisher_state.hpp"
#include "revisit.hpp"
#include "run_context.hpp"

namespace ghn {

void collect_comments(RelatedItems& page) {
    if (!page.room || !page.site.publisher_comments) return;
    if (page.discussion) return Comments(page.engine).complete_page(page);
    const auto identity = page.known ? page.known->item_id : item_identity(page.run.spec, page.key);
    Comments(page.engine).inline_page(page.run, page.site, page.got, page.raw, page.charset, page.key, identity,
                                      page.rendered, page.event, *page.room);
}

void Comments::complete_page(RelatedItems& page) {
    auto& discussion = *page.discussion;
    auto& run = page.run;
    const auto& site = page.site;
    const auto& event = *page.event;
    const auto& key = page.key;
    const auto& response = page.got.response;
    const auto& final_url = discussion.url;
    const auto& cursor_scope = discussion.scope;
    if (discussion.comments.ambiguous_next) run.refuse(final_url, "publisher_comment_pagination_ambiguous");
    if (discussion.comments.next_out_of_scope) run.refuse(final_url, "publisher_comment_next_out_of_scope");
    if (discussion.missing) {
        run.refuse(final_url, "publisher_comment_page_unavailable",
                   "resumed HTML page did not contain mapped comments");
        return;
    }
    if (!discussion.pending) {
        if (discussion.comments.unreadable)
            run.count(site, "publisher_comments_unreadable", discussion.comments.unreadable);
        return;
    }
    if (!emit_publisher_comments(run, site, page.got, page.raw, page.charset, event, final_url, key,
                                 discussion.comments, *page.room))
        return;
    bool queued = true;
    engine_.state_.transaction([&] {
        if (!discussion.comments.next.empty()) {
            auto progress = json::Value::object();
            progress.set("root", final_url);
            progress.set("entry", discussion.comments.next);
            progress.set("next", discussion.comments.next);
            progress.set("revision", site.publisher_comments->revision);
            progress.set("visited", json::Value::array());
            const auto now = now_seconds();
            if (!site.publisher_comments->revisit_after_seconds.empty() && engine_.options_.page_namespace.empty() &&
                !engine_.options_.watch_request_max_items) {
                progress.set("started_at", page.known ? std::min(now, page.known->first_seen) : now);
            }
            const auto result =
                engine_.state_.queue_publisher_comment_page(run.spec.watch_id + ":" + site.site_id, event.item_id,
                                                            std::move(progress), now, cursor_scope, key + "\n");
            if (!result.admitted) {
                queued = false;
                return;
            }
            if (!result.replaced_page.empty())
                engine_.state_.control_erase(cursor_scope, key + "\n" + sha256_hex(result.replaced_page));
        }
        engine_.state_.control_erase(cursor_scope, key);
        if (discussion.direct && !event.provider.has("render")) {
            engine_.state_.set_item_validators(run.spec.watch_id, key, response.header("etag"),
                                               response.header("last-modified"));
            discussion.bind_validators();
        }
        if (discussion.revisit) engine_.state_.touch_item(run.spec.watch_id, key, engine_.pacer_.now(), true);
        engine_.state_.finish_publisher_lead(run.spec.watch_id, site.site_id, event.item_id);
    });
    if (!queued) run.count(site, "publisher_comment_frontier_full");
}

static void checkpoint_publisher_comment_budget(State& state, const std::string& scope, const std::string& site,
                                                const std::string& run_id, int used) {
    auto budget = json::Value::object();
    budget.set("run_id", run_id);
    budget.set("used", used);
    state.control_set(scope, site, json::dump(budget));
}

Comments::Budget Comments::budget(const Run& run, const Site& site) const {
    if (!site.publisher_comments) return {};
    const auto& spec = run.spec;
    const auto& plan = *site.publisher_comments;
    const auto comment_room = [&](const char* kind, int limit) {
        if (limit == 0 || !engine_.options_.resumable_run) return limit;
        const auto stored = engine_.state_.control_get(kind + spec.watch_id, site.site_id);
        if (stored) {
            const auto budget = json::parse(*stored);
            if (budget.str("run_id") == run.run_id)
                return limit - static_cast<int>(std::clamp<int64_t>(budget.integer("used"), 0, limit));
        }
        return limit;
    };
    return {comment_room("publisher_comment_items:", plan.items_per_run),
            comment_room("publisher_comment_pages:", plan.next.empty() ? 0 : plan.pages_per_run)};
}

bool Comments::resumed_html_comments_missing(const PublisherCommentPage& page, State& state,
                                    const std::string& cursor_scope, const std::string& cursor_key) {
    return !page.structured && page.rows.empty() && state.control_get(cursor_scope, cursor_key).has_value();
}

static std::string publisher_comment_cursor_scope(const std::string& watch, long long retained_id) {
    if (retained_id) return "publisher_comment_retained_cursor:" + watch + ":" + std::to_string(retained_id);
    return "publisher_comment_cursor:" + watch;
}

namespace {
std::string pending_scope(const Spec& spec, const Site& site) {
    return "inline_comments:" + spec.watch_id + ":" + site.site_id + ":" + spec.digest;
}
}  // namespace

std::set<std::string> Comments::resume(Visit& visit, std::vector<State::PublisherLead>& leads) {
    std::set<std::string> pending;
    if (!visit.site.publisher_comments || visit.site.keeps_discovery_url() || engine_.options_.afresh) return pending;
    std::vector<State::PublisherLead> prior;
    for (const auto& [key, url] : visit.state.control_list(pending_scope(visit.spec, visit.site), "", 500)) {
        if (page_item_key(visit.spec, visit.site, url) != key || !visit.site.allows(public_http_host(url))) continue;
        pending.insert(key);
        prior.emplace_back(url, "", "");
    }
    leads.insert(leads.begin(), prior.begin(), prior.end());
    return pending;
}

void Comments::mark_pending(const Spec& spec, const Site& site, const std::string& key, const std::string& url) {
    if (!engine_.options_.afresh) engine_.state_.control_set(pending_scope(spec, site), key, url);
}

void Comments::inline_page(Run& run, const Site& site, const Got& got, const RawBody& raw,
                           const std::string& charset, const std::string& key, const std::string& parent_id,
                           const std::string* rendered, const EventRecord* parent, int& room) {
    const auto& response = got.response;
    const auto root = publisher_url(response.final_url);
    if (root.empty()) throw std::runtime_error("invalid comment source URL");
    auto page = engine_.pages_->comments(run.spec, site, rendered ? *rendered : response.body,
        rendered ? "text/html; charset=utf-8" : response.header("content-type"), root, root);
    const auto scope = publisher_comment_cursor_scope(run.spec.watch_id, 0);
    if (!engine_.options_.afresh && resumed_html_comments_missing(page, engine_.state_, scope, key)) {
        run.refuse(root, "publisher_comment_page_unavailable", "resumed HTML page did not contain mapped comments");
        return;
    }
    EventRecord article;
    article.item_id = parent_id;
    article.community = json::Value::object();
    article.community.set("id", site.site_id);
    article.community.set("name", site.site_id);
    article.community.set("kind", "outlet");
    if (parent) article.provider = parent->provider;
    if (emit_publisher_comments(run, site, got, raw, charset, article, root, key, page, room) && !engine_.options_.afresh)
        engine_.state_.transaction([&] {
            engine_.state_.control_erase(scope, key);
            engine_.state_.control_erase(pending_scope(run.spec, site), key);
        });
}

bool Comments::emit_publisher_comments(Run& run, const Site& site, const Got& got, const RawBody& raw,
                                     const std::string& charset, const EventRecord& article, const std::string& root,
                                     const std::string& cursor_key, PublisherCommentPage& page, int& room, long long retained_id) {
    const auto& spec = run.spec;
    const auto watch = publisher_comment_state_watch(spec.watch_id);
    const auto host = public_http_host(root);
    const auto fetched_url = publisher_url(got.response.final_url);
    const auto cursor_scope = publisher_comment_cursor_scope(spec.watch_id, retained_id);
    const auto structured_observation = "publisher_comment_structured:" + spec.watch_id;
    if (page.unreadable) run.count(site, "publisher_comments_unreadable", page.unreadable);
    std::map<std::string, int> counts;
    for (const auto& comment : page.rows) ++counts[comment.id];
    const bool fresh = engine_.options_.afresh && !site.keeps_discovery_url();
    const auto cursor = fresh ? std::nullopt : engine_.state_.control_get(cursor_scope, cursor_key);
    if (cursor && !cursor->empty() && counts[*cursor] == 1) {
        const auto processed = std::find_if(page.rows.begin(), page.rows.end(),
                                            [&](const auto& comment) { return comment.id == *cursor; });
        std::rotate(page.rows.begin(), std::next(processed), page.rows.end());
    }
    Batch batch{engine_, run, site, got, raw, room};
    const auto consumed = batch.consume(0, page.rows.size(), Batch::Limit::reserve_on_change, [&](size_t row) {
        auto& comment = page.rows[row];
        if (counts[comment.id] != 1) {
            run.count(site, "publisher_comment_id_ambiguous");
            return true;
        }
        EventRecord event;
        event.item_id = publisher_comment_id(spec.record_source, article.item_id, comment.id);
        // The article can repeat a preview of a comment already observed in the configured JSON feed.
        if (site.publisher_comments->json && !page.structured && engine_.state_.control_get(structured_observation, event.item_id)) {
            engine_.state_.control_set(cursor_scope, cursor_key, comment.id);
            return true;
        }
        const auto known = fresh ? std::nullopt : engine_.state_.item(watch, event.item_id);
        if (retained_id && known) {
            // A superseded entry can still carry missing replies. Prefer observations from the current entry.
            engine_.state_.control_set(cursor_scope, cursor_key, comment.id);
            return true;
        }
        event.item_kind = "comment";
        event.collected_via = "comments";
        event.community = article.community;
        event.thread = json::Value::object();
        event.thread.set("post_id", event.item_id);
        event.thread.set("root_id", article.item_id);
        event.provider = json::Value::object();
        event.provider.set("publisher_comment_id", comment.id);
        if (!comment.reply_id.empty()) {
            event.thread.set("parent_id", publisher_comment_id(spec.record_source, article.item_id, comment.reply_id));
            event.thread.set("post_kind", "reply");
            event.provider.set("publisher_parent_id", comment.reply_id);
        }
        if (!comment.author_id.empty() || !comment.author_name.empty()) {
            event.author = json::Value::object();
            event.author.set("scope", host.find(':') == std::string::npos ? host : "publisher-" + sha256_hex(host));
            if (!comment.author_id.empty()) event.author.set("id", comment.author_id);
            if (!comment.author_name.empty()) event.author.set("name", comment.author_name);
        }
        if (const auto* render = article.provider.find("render")) {
            event.provider.set("render", *render);
            event.revision = article.revision;
        }
        comment.content.method = page.structured ? "publisher_comment_json" : "publisher_comment_html";
        const auto target = publisher_url(comment.permalink);
        const bool explicit_link = is_authored_http_url(comment.permalink) && (target == root || target == fetched_url);
        auto permalink = explicit_link ? comment.permalink : root;
        if (known && known->url != root && is_authored_http_url(known->url)) {
            const auto previous = publisher_url(known->url);
            // A duplicate on another continuation should not replace a saved permalink.
            const bool keep_previous = !explicit_link || (target != root && target != previous);
            if (keep_previous && (previous == root || publisher_comment_page_allowed(site, root, previous)))
                permalink = known->url;
        }
        std::optional<bool> admitted;
        const auto reserve_delivery = [&] {
            admitted = room > 0 && (!engine_.options_.primary_delivery_room || engine_.options_.primary_delivery_room() > 0) &&
                engine_.reserve_request_item(run.run_id, event.item_id);
            return *admitted;
        };
        batch.keep(event.item_id, known, false, permalink, std::move(comment.content), event, charset, [&] {
            if (fresh) return;
            engine_.state_.control_set(cursor_scope, cursor_key, comment.id);
            if (page.structured)
                engine_.state_.control_set(structured_observation, event.item_id, "1");
            if (engine_.options_.resumable_run && admitted.value_or(false))
                checkpoint_publisher_comment_budget(engine_.state_, "publisher_comment_items:" + spec.watch_id,
                    site.site_id, run.run_id, site.publisher_comments->items_per_run - room + 1);
        }, reserve_delivery);
        return admitted != false;
    });
    batch.finish();
    if (consumed < page.rows.size()) run.count(site, "publisher_comments_deferred");
    return consumed == page.rows.size();
}

void Comments::read_publisher_comment_pages(Run& run, const Site& site, int& item_room, int& page_room,
                                          int& requested, int attempts) {
    const auto& spec = run.spec;
    const auto& plan = *site.publisher_comments;
    std::optional<Site> anonymous;
    if (plan.json) {
        anonymous = site;
        anonymous->cookies.clear();
        if (!plan.json->host.empty()) anonymous->hosts = {plan.json->host};
        if (!plan.json->terms_decision.empty()) anonymous->terms_decision = plan.json->terms_decision;
    }
    const auto scope = spec.watch_id + ":" + site.site_id;
    const auto items_available = [&] {
        return item_room > 0 && (!engine_.options_.primary_delivery_room || engine_.options_.primary_delivery_room() > 0);
    };
    const PublisherScope article_scope(site);
    int examined = 0;
    while (items_available() && page_room > 0 && attempts > 0 && requested < site.max_items_per_run &&
           !(engine_.options_.cancelled && engine_.options_.cancelled()) && examined++ < plan.pages_per_run + 64) {
        const auto jobs = engine_.state_.due_publisher_comment_pages(scope, now_seconds(), 1);
        if (jobs.empty()) return;
        const auto& [article_id, saved, retained_id] = jobs.front();
        const auto cursor_scope = publisher_comment_cursor_scope(spec.watch_id, retained_id);
        auto progress = json::parse(saved);
        const auto root = progress.str("root"), url = progress.str("next");
        const auto cursor = publisher_item_key(site, article_id) + "\n" + sha256_hex(url);
        const auto allows_page = [&](const std::string& candidate) {
            return publisher_comment_page_allowed(site, root, candidate);
        };
        const auto postpone = [&] {
            engine_.state_.save_publisher_comment_page(scope, article_id, saved, now_seconds() + 30, retained_id);
        };
        const auto defer_after_page_failure = [&] {
            const auto replacement = progress.str("replacement_entry");
            if (retained_id || replacement.empty() || !allows_page(replacement) ||
                (engine_.options_.cancelled && engine_.options_.cancelled())) {
                postpone();
                return;
            }
            long long parked = 0;
            const auto now = now_seconds();
            engine_.state_.transaction([&] {
                auto previous = json::parse(saved);
                previous.erase("replacement_entry");
                parked = engine_.state_.retain_publisher_comment_page(scope, article_id, json::dump(previous), now + 30);
                if (!parked) return;
                if (const auto offset = engine_.state_.control_get(cursor_scope, cursor)) {
                    engine_.state_.control_set(publisher_comment_cursor_scope(spec.watch_id, parked), cursor, *offset);
                    engine_.state_.control_erase(cursor_scope, cursor);
                }
                progress.set("entry", replacement);
                progress.set("next", replacement);
                progress.set("visited", json::Value::array());
                progress.erase("replacement_entry");
                engine_.state_.save_publisher_comment_page(scope, article_id, json::dump(progress), now);
            });
            if (parked) run.count(site, "publisher_comment_scan_retained");
            else postpone();
        };
        const auto finish = [&](bool reschedule) {
            if (retained_id) {
                engine_.state_.transaction([&] {
                    engine_.state_.control_erase(cursor_scope, cursor);
                    engine_.state_.finish_publisher_comment_pages(scope, article_id, retained_id);
                });
                return;
            }
            auto entry = progress.str("entry");
            const auto replacement = progress.str("replacement_entry");
            const bool adopt = progress.str("revision") == plan.revision && !replacement.empty() &&
                allows_page(replacement);
            const auto* started_at = progress.find("started_at");
            std::optional<double> due;
            if (adopt) {
                entry = replacement;
                due = now_seconds();
            } else if (reschedule && !entry.empty() && started_at && started_at->is_number() && allows_page(entry)) {
                due = Revisit(plan.revisit_after_seconds).after_scan(started_at->as_number(), now_seconds());
            }
            if (due) {
                progress.set("entry", entry);
                progress.set("next", entry);
                progress.set("visited", json::Value::array());
                progress.erase("replacement_entry");
            }
            engine_.state_.transaction([&] {
                engine_.state_.control_erase(cursor_scope, cursor);
                if (due) engine_.state_.save_publisher_comment_page(scope, article_id, json::dump(progress), *due);
                else engine_.state_.finish_publisher_comment_pages(scope, article_id);
            });
            if (adopt) run.count(site, "publisher_comment_entry_adopted");
            else if (due) run.count(site, "publisher_comment_revisit_scheduled");
        };
        if (progress.str("revision") != plan.revision || !allows_page(url)) {
            finish(false);
            run.count(site, "publisher_comment_scope_changed");
            continue;
        }
        if (!article_scope.article(article_id) || !article_scope.discovery(root)) {
            postpone();
            continue;
        }
        const auto article_gate = engine_.decisions_.gate(spec.record_source, public_http_host(root), site.terms_decision);
        if (!article_gate.ok) {
            run.refuse(root, "publisher_comment_article_unadmitted", article_gate.code);
            postpone();
            continue;
        }
        if (!engine_.reserve_page_request(run, site, false)) return;
        engine_.state_.control_set("publisher_comment_turn:" + spec.watch_id, site.site_id, "article");
        ++requested;
        --page_room;
        --attempts;
        if (engine_.options_.resumable_run)
            checkpoint_publisher_comment_budget(engine_.state_, "publisher_comment_pages:" + spec.watch_id,
                site.site_id, run.run_id, plan.pages_per_run - page_room);
        const auto got = engine_.get(run, anonymous ? *anonymous : site, url, {}, false, nullptr, 0, nullptr, allows_page);
        const auto& response = got.response;
        if (!got.ok) { defer_after_page_failure(); continue; }
        if (response.status == 404 || response.status == 410) {
            finish(true);
            run.refuse(url, "publisher_comment_page_unavailable", "HTTP " + std::to_string(response.status));
            continue;
        }
        const auto type = response.content_type();
        const bool json_type = type == "application/json" || type == "text/json" ||
                               (starts_with(type, "application/") && ends_with(type, "+json"));
        const bool jsonp_type = type == "application/javascript" || type == "text/javascript" || type == "application/x-javascript";
        const bool eligible_type = plan.json ? json_type || (plan.json->format == "jsonp" && jsonp_type) :
            type == "text/html" || type == "application/xhtml+xml";
        if (response.status != 200 || response.truncated || !eligible_type) {
            run.refuse(url, "publisher_comment_page_unavailable", plan.json ? "expected a complete structured response" :
                       "expected a complete HTML response");
            defer_after_page_failure();
            continue;
        }
        const auto final_url = publisher_url(response.final_url);
        auto& visited = progress.find("visited")->as_array();
        const auto contains = [&](const std::string& target) {
            return std::find(visited.begin(), visited.end(), json::Value(sha256_hex(target))) != visited.end();
        };
        if (contains(final_url)) {
            run.refuse(url, "publisher_comment_pagination_cycle");
            finish(true);
            continue;
        }
        EventRecord article;
        article.item_id = article_id;
        article.community = json::Value::object();
        article.community.set("id", site.site_id);
        article.community.set("name", site.site_id);
        article.community.set("kind", "outlet");
        article.provider = json::Value::object();
        try {
            std::string charset;
            PublisherCommentPage page;
            if (plan.json) {
                charset = "utf-8";
                page = engine_.pages_->comments(spec, site, response.body, "", root, final_url);
            } else if (site.render_html && (!site.render_when_needed || asks_for_javascript(response.body))) {
                decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
                auto rendered = engine_.render_page(run, site, response);
                article.revision = json::dump(json::Array{rendered.evidence.str("config_digest"),
                    rendered.evidence.str("browser_sha256"), rendered.evidence.str("driver_revision")});
                article.provider.set("render", std::move(rendered.evidence));
                page = engine_.pages_->comments(spec, site, rendered.html, "text/html; charset=utf-8", root, final_url);
            } else {
                decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
                page = engine_.pages_->comments(spec, site, response.body, response.header("content-type"), root, final_url);
            }
            if (resumed_html_comments_missing(page, engine_.state_, cursor_scope, cursor)) {
                run.refuse(url, "publisher_comment_page_unavailable", "resumed HTML page did not contain mapped comments");
                defer_after_page_failure();
                continue;
            }
            const RawBody raw{sha256_hex(response.body), type, response.body, spec.record_source};
            if (!emit_publisher_comments(run, site, got, raw, charset, article, root, cursor, page, item_room, retained_id)) return;
            visited.emplace_back(sha256_hex(final_url));
            if (page.ambiguous_next) run.refuse(url, "publisher_comment_pagination_ambiguous");
            if (page.next_out_of_scope) run.refuse(url, "publisher_comment_next_out_of_scope");
            if (!page.next.empty() && contains(page.next)) {
                run.refuse(url, "publisher_comment_pagination_cycle");
                page.next.clear();
            }
            if (!page.next.empty() && visited.size() >= static_cast<size_t>(plan.max_pages_per_thread)) {
                run.refuse(url, "publisher_comment_pagination_limit");
                page.next.clear();
            }
            progress.set("next", page.next);
            if (page.next.empty()) finish(true);
            else engine_.state_.transaction([&] {
                engine_.state_.control_erase(cursor_scope, cursor);
                engine_.state_.save_publisher_comment_page(scope, article_id, json::dump(progress), now_seconds(), retained_id);
            });
            run.count(site, "publisher_comment_pages_read");
        } catch (const BlockedPage&) {
            defer_after_page_failure();
        } catch (const std::exception& e) {
            run.refuse(url, "publisher_comment_extraction_failed", e.what());
            defer_after_page_failure();
        }
    }
}

}  // namespace ghn
