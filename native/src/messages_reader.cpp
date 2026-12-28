#include "compat/messages.hpp"
#include "source_readers.hpp"

#include <algorithm>
#include <climits>

#include "robots_entry.hpp"
#include "run_context.hpp"

namespace ghn {

std::string message_page_revision(const Spec& spec) {
    return compat::messages::page_version + spec.digest + ":";
}

std::string message_page_links(const Spec& spec) {
    return compat::messages::next_scope + spec.watch_id;
}

std::string message_validator_scope(const Spec& spec) {
    return compat::messages::validators + spec.watch_id;
}

bool message_has_validator(State& state, const Spec& spec, const std::string& key, const std::string& url,
                           const SeenItem& known) {
    const auto binding = http_validator_binding(url, known.etag, known.last_modified, known.content_sha256);
    return !binding.empty() && state.control_get(message_validator_scope(spec), key) == binding;
}

void save_message_validator(State& state, const Spec& spec, const std::string& key, const Response& response,
                            const std::string& observation) {
    const auto scope = message_validator_scope(spec);
    const auto binding = direct_response(response, response.url)
                             ? http_validator_binding(response.url, response.header("etag"),
                                                      response.header("last-modified"), observation)
                             : "";
    if (binding.empty())
        state.control_erase(scope, key);
    else
        state.control_set(scope, key, binding);
}

void SourceReaders::read_message_pages(Run& run, const Site& site) {
    const auto& spec = run.spec;
    const auto scope = compat::messages::page_scope + spec.watch_id + ":" + site.site_id;
    struct Page {
        std::string url, root_key;
        long long pass;
        bool new_pass;
    };
    std::deque<Page> pending;
    std::set<std::string> roots;
    for (const auto& seed : site.seeds) {
        const auto root = canonical_url(seed.url);
        if (!roots.insert(root).second) continue;
        const auto root_key = sha256_hex(root);
        const auto previous = engine_.state_.control_get(scope, root_key);
        const auto saved = previous ? json::parse(*previous) : json::Value::object();
        const auto resume = saved.str("next");
        const bool continuing = saved.str("revision") == spec.digest && site.allows_public_url(resume);
        pending.push_back(
            {continuing ? resume : root, root_key, saved.integer("pass") + (continuing ? 0 : 1), !continuing});
    }
    if (const auto turn = engine_.state_.control_get(scope, "next_root")) {
        auto first =
            std::find_if(pending.begin(), pending.end(), [&](const auto& page) { return page.root_key == *turn; });
        if (first != pending.end()) std::rotate(pending.begin(), first, pending.end());
    }

    int pages = 0, emitted = 0;
    while (!pending.empty() && pages < site.max_pages_per_run && emitted < site.max_items_per_run &&
           !(engine_.options_.cancelled && engine_.options_.cancelled())) {
        auto page = std::move(pending.front());
        pending.pop_front();
        ++pages;
        run.count(site, "message_pages_attempted");
        const auto key = item_key(site, page.url);
        const auto known = engine_.state_.item(spec.watch_id, key);
        const bool cached = known && starts_with(known->content_sha256, message_page_revision(spec));
        Headers headers;
        if (cached && message_has_validator(engine_.state_, spec, key, page.url, *known)) {
            if (!known->etag.empty()) headers.emplace_back("If-None-Match", known->etag);
            if (!known->last_modified.empty()) headers.emplace_back("If-Modified-Since", known->last_modified);
        }
        auto got = engine_.get(run, site, page.url, headers);
        if (!got.ok) continue;
        const auto& response = got.response;
        const auto cache = message_page_links(spec);
        std::optional<std::string> next;
        if (response.status == 304 && !headers.empty() && direct_response(response, page.url)) {
            next = engine_.state_.control_get(cache, key);
            run.count(site, "message_page_not_modified");
        } else if (response.status == 404 || response.status == 410) {
            run.refuse(page.url,
                       site.public_pages == PublicPages::directory ? compat::messages::unavailable
                                                                   : "public_message_page_unavailable",
                       "HTTP " + std::to_string(response.status));
            next = "";  // Next sweep starts at the admitted seed.
        } else if (response.status == 200 && !response.truncated) {
            try {
                next = emit_message_rows(run, site, key, known, false, page.url, got, emitted);
            } catch (const std::exception& e) {
                run.refuse(page.url, "extraction_failed", e.what());
            }
            if (!next) {
                pending.push_back(std::move(page));
                break;  // A partially processed page remains first in this chain.
            }
        } else {
            run.refuse(page.url,
                       site.public_pages == PublicPages::directory ? compat::messages::unavailable
                                                                   : "public_message_page_unavailable",
                       response.truncated ? "page exceeded the response limit"
                                          : "HTTP " + std::to_string(response.status));
        }
        if (!next) continue;
        if (!next->empty() && !site.allows_public_url(*next)) next->clear();

        const auto visited = scope + ":visited:" + page.root_key;
        const auto pass = std::to_string(page.pass);
        bool cycle = false;
        engine_.state_.transaction([&] {
            if (!next->empty()) {
                if (page.new_pass) engine_.state_.control_clear(visited);
                engine_.state_.control_set(visited, sha256_hex(page.url), pass);
                const auto final_url = canonical_url(response.final_url);
                if (final_url != page.url) engine_.state_.control_set(visited, sha256_hex(final_url), pass);
                cycle = engine_.state_.control_get(visited, sha256_hex(*next)) == pass;
                if (cycle) next->clear();
            }
            if (next->empty()) engine_.state_.control_clear(visited);
            auto saved = json::Value::object();
            saved.set("revision", spec.digest);
            saved.set("pass", page.pass);
            saved.set("next", *next);
            engine_.state_.control_set(scope, page.root_key, json::dump(saved));
        });
        if (cycle)
            run.refuse(page.url, site.public_pages == PublicPages::directory ? compat::messages::cycle
                                                                             : "public_message_pagination_cycle");
        if (!next->empty()) {
            page.url = std::move(*next);
            page.new_pass = false;
            pending.push_back(std::move(page));
        }
    }
    engine_.state_.control_set(scope, "next_root", pending.empty() ? "" : pending.front().root_key);
}

std::optional<std::string> SourceReaders::emit_message_rows(Run& run, const Site& site, const std::string& key,
                                                            const std::optional<SeenItem>& known, bool revisit,
                                                            const std::string& url, const Got& got, int& emitted) {
    const auto& spec = run.spec;
    const auto& response = got.response;
    const auto& mapping = *site.message_rows;
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
    const auto fingerprint = message_page_revision(spec) + sha256_hex(response.final_url + "\n" + raw.sha256);
    const auto page_id = known ? known->item_id : item_identity(spec, key);
    const auto page_version = known ? known->version : 1;
    const bool unchanged = known && known->content_sha256 == fingerprint;
    auto save_page = [&](bool complete) {
        const bool retain_validators = complete && direct_response(response, url);
        engine_.state_.save_item(spec.watch_id, key, page_id, url, retain_validators ? response.header("etag") : "",
                                 retain_validators ? response.header("last-modified") : "", complete ? fingerprint : "",
                                 page_version, engine_.pacer_.now(), complete && !unchanged, complete && revisit);
        if (complete) save_message_validator(engine_.state_, spec, key, response, fingerprint);
    };
    if (unchanged) {
        engine_.state_.transaction([&] { save_page(true); });
        run.count(site, "message_page_unchanged");
        return engine_.state_.control_get(message_page_links(spec), key).value_or("");
    }
    // A partial traversal needs the full page again. Clear validators before staging any rows.
    save_page(false);
    std::string charset;
    decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset,
                site.extraction.default_encoding);
    auto read =
        engine_.pages_->messages(spec, site, response.body, response.header("content-type"), response.final_url);
    std::set<std::string> following;
    if (!mapping.next.empty()) {
        for (const auto& href : read.next) {
            if (href.empty()) continue;
            auto target = canonical_url(url_join(response.final_url, href));
            const auto access = site.public_page_access(target);
            if (access == PublicPageAccess::out_of_scope) {
                run.refuse(url, site.public_pages == PublicPages::directory ? compat::messages::next_outside
                                                                            : "public_message_next_page_out_of_scope");
            } else if (access == PublicPageAccess::allowed) {
                following.insert(std::move(target));
            }
        }
    }
    if (following.size() > 1)
        run.refuse(url, site.public_pages == PublicPages::directory ? compat::messages::ambiguous
                                                                    : "public_message_pagination_ambiguous");
    const auto next = following.size() == 1 ? *following.begin() : "";
    auto messages = std::move(read.rows);
    if (read.unreadable) run.count(site, "message_rows_unreadable", read.unreadable);
    if (messages.empty()) {
        run.refuse(url,
                   site.public_pages == PublicPages::directory ? compat::messages::no_rows
                                                               : "public_message_rows_missing",
                   "no readable message rows");
        if (mapping.next.empty()) return std::nullopt;
    }
    std::map<std::string, int> counts;
    for (const auto& message : messages)
        ++counts[message.id];
    const auto cursor_scope = compat::messages::cursor + spec.watch_id;
    if (const auto previous = engine_.state_.control_get(cursor_scope, key); previous && !previous->empty()) {
        auto position = std::find_if(messages.begin(), messages.end(),
                                     [&](const auto& message) { return message.id == *previous; });
        if (position != messages.end()) std::rotate(messages.begin(), std::next(position), messages.end());
    }
    const auto emitted_before = emitted;
    bool complete = true;
    std::string last_processed;
    for (auto& message : messages) {
        if (counts[message.id] > 1) {
            run.count(site, "message_id_ambiguous");
            continue;
        }
        const auto message_key = site.site_id + compat::messages::message_key + message.id;
        if ((engine_.options_.cancelled && engine_.options_.cancelled()) || emitted >= site.max_items_per_run ||
            !engine_.reserve_request_item(run.run_id, message_key)) {
            run.count(site, "deferred");
            complete = false;
            break;
        }
        auto prior = engine_.state_.item(spec.watch_id, message_key);
        const auto& permalink = site.allows_public_url(message.permalink)     ? message.permalink
                                : prior && site.allows_public_url(prior->url) ? prior->url
                                                                              : response.final_url;
        EventRecord evidence;
        evidence.provider = json::Value::object();
        evidence.provider.set("public_message_id", message.id);
        if (!mapping.reply.empty()) {
            evidence.thread = json::Value::object();
            evidence.thread.set("post_id", prior ? prior->item_id : item_identity(spec, message_key));
            if (!message.reply_id.empty() && site.allows_public_url(message.reply_url) &&
                url_host(message.reply_url) == url_host(response.final_url) && got.robots &&
                got.robots->rules.allowed(message.reply_url)) {
                const auto parent_key = site.site_id + compat::messages::message_key + message.reply_id;
                evidence.thread.set("parent_id", item_identity(spec, parent_key));
                evidence.thread.set("post_kind", "reply");
                auto reply = json::Value::object();
                reply.set("public_message_id", message.reply_id);
                reply.set("url", message.reply_url);
                evidence.provider.set("public_reply", std::move(reply));
                evidence.revision = message.reply_url;
            }
        }
        if (engine_.emit_extracted(run, site, message_key, prior, false, permalink, "", got, std::move(message.content),
                                   raw, charset, &evidence)) {
            ++emitted;
            if (engine_.options_.on_items && engine_.options_.stage_items && emitted % 2000 == 0) engine_.flush(run);
        }
        last_processed = message.id;
    }
    if (emitted > emitted_before && !engine_.options_.stage_items) {
        std::lock_guard<std::mutex> g(run.mu);
        run.raw.push_back(std::move(raw));
    }
    if (complete) {
        engine_.state_.transaction([&] {
            save_page(true);
            engine_.state_.control_set(cursor_scope, key, "");
            if (!mapping.next.empty()) engine_.state_.control_set(message_page_links(spec), key, next);
        });
    } else if (!last_processed.empty()) {
        engine_.state_.control_set(cursor_scope, key, last_processed);
    }
    if (!complete) return std::nullopt;
    return next;
}

}  // namespace ghn
