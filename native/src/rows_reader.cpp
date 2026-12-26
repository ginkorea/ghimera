#include "rows_reader.hpp"

#include <algorithm>
#include <climits>
#include <set>

#include "api.hpp"
#include "api_page.hpp"
#include "picture_ability.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

std::optional<EventRecord> RowsReader::row(Visit& visit, const Seed& seed, const json::Value& value,
                                           const std::string& url, const std::string& why) {
    const auto& mapping = *seed.records;
    try {
        return read_record(value, mapping, mapping.date_zone.empty() ? visit.site.extraction.timezone : mapping.date_zone, seed.url);
    } catch (const std::invalid_argument& error) {
        visit.refuse(url, "record_unreadable", why.empty() ? error.what() : why);
        return std::nullopt;
    }
}

Extracted RowsReader::content(const Visit& visit, EventRecord& event, const char* method) {
    const auto& language = visit.site.extraction.language;
    Extracted read{event.title, event.published, event.organiser, event.body, language.empty() ? "und" : language,
            language.empty() ? "undetermined" : "declared", std::move(event.links), {}, method};
    if (visit.site.media.capture && !event.withdrawn && !read.links.empty())
        read.media = row_media(event.url, visit.site.media, read.links);
    return read;
}

void DocumentReader::read(Visit& visit, const Seed& seed) {
    const auto& [spec, site, state] = std::tie(visit.spec, visit.site, visit.state);
    const auto& mapping = *seed.records;
    const auto page_key = "records " + spec.watch_id + " " + site.site_id + " " + seed.url;
    const auto projection_scope = "records_projection";
    // Older completions did not include exact event times in the observed item digest.
    const auto projection_revision = "event-fields/1:" + spec.digest;
    const auto projection = state.control_get(projection_scope, page_key);
    const auto saved = state.page(page_key);
    // A decision can change even when the document bytes have not.
    const bool attachments = site.media.capture && !mapping.links_path.empty();
    const auto* held = !attachments && saved && projection == projection_revision ? &*saved : nullptr;
    Headers headers;
    if (held && held->response_url == seed.url) {
        if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
        if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
    }
    const auto got = visit.get(seed.url, headers);
    if (!got.ok) return;
    const auto& response = got.response;
    visit.list_page();
    visit.count("list_pages");
    const bool direct = direct_response(response, seed.url);
    if (response.status == 304) {
        if (!direct || headers.empty() || response.truncated)
            visit.refuse(seed.url, "list_unavailable", "HTTP 304 without a completed projection for the effective URL");
        else visit.count("list_not_modified");
        return;
    }
    if (response.status != 200 || response.truncated) {
        visit.refuse(seed.url, "list_unavailable", response.truncated ? "records document exceeded the byte limit" :
                     "HTTP " + std::to_string(response.status));
        return;
    }
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
    const auto save_projection = [&] {
        state.transaction([&] {
            state.save_page(page_key, direct ? response.header("etag") : "",
                            direct ? response.header("last-modified") : "", raw.sha256, visit.now(), response.final_url);
            state.control_set(projection_scope, page_key, projection_revision);
        });
    };
    if (held && held->body_sha256 == raw.sha256 && held->response_url == response.final_url) {
        save_projection();
        visit.count("list_unchanged");
        return;
    }
    json::Array rows;
    try { rows = records_of(response.body, mapping); }
    catch (const std::invalid_argument& error) { visit.refuse(seed.url, "list_unreadable", error.what()); return; }

    // A partially delivered replacement can change rows even if the server later restores
    // the previous document. Clear both markers before writing rows so rollback also rereads it.
    if (saved || projection) state.transaction([&] {
        state.save_page(page_key, "", "", "", visit.now());
        state.control_erase(projection_scope, page_key);
    });
    int kept = 0;
    bool caught_up = true;
    size_t index = 0;
    for (const auto& value : rows) {
        if (visit.stopped()) { caught_up = false; break; }
        const auto row_url = seed.url + "#" + std::to_string(index++);
        if (record_missing(value, mapping)) { visit.count("records_skipped"); continue; }
        auto event = row(visit, seed, value, row_url);
        if (!event) continue;
        visit.candidate();
        const auto key = site.site_id + ":" + event->key;
        const auto known = state.item(spec.watch_id, key);
        if (kept >= site.max_items_per_run) {
            const auto published = event->published ? event->published->iso : "";
            auto authored = event->links;
            if (spec.rules().links_from_text) append_http_links(authored, plain_http_links(event->body), 200);
            auto links = json::Value::array();
            for (const auto& link : authored) links.push(link);
            if (attachments || !known || known->url != event->url ||
                known->content_sha256 != observed_content_digest(event->title, published, event->body, links, event_fields(*event))) {
                visit.count("deferred");
                caught_up = false;
            }
            continue;
        }
        auto read = content(visit, *event, "records");
        if (visit.keep(key, known, event->url, got, std::move(read), raw, *event)) visit.flush_after(++kept);
    }
    if (caught_up && !visit.stopped()) save_projection();
    if (kept) visit.keep_raw(std::move(raw));
}

void ApiReader::read(Visit& visit, const Seed& seed) {
    const auto& [spec, site, state] = std::tie(visit.spec, visit.site, visit.state);
    const auto& api = *seed.api;
    const auto& mapping = *seed.records;
    if (spec.rules().api_replay_only && !visit.replaying()) {
        visit.refuse(seed.url, spec.record_source + "_structured_replay_only");
        return;
    }
    Got got;
    got.gate = visit.gate(seed.url);
    if (!got.gate.ok) {
        visit.refuse(seed.url, got.gate.code, got.gate.detail);
        return;
    }
    if (!got.gate.api_terms) {
        visit.refuse(seed.url, "api_terms_required", "the endpoint requires an API terms decision");
        return;
    }
    const auto credential = api_credential(api);
    if (!credential) {
        visit.refuse(seed.url, "api_credential_unavailable");
        return;
    }
    const auto checkpoint = sha256_hex(spec.watch_id + "\n" + spec.digest + "\n" + site.site_id + "\n" + seed.url);
    const auto saved = state.control_get("api_progress", checkpoint);
    auto progress = saved ? json::parse(*saved) : json::Value::object();
    if (!progress.has("seen")) progress.set("seen", json::Value::array());
    std::set<std::string> seen;
    for (const auto& token : progress.find("seen")->as_array()) seen.insert(token.as_string());
    const auto persist = [&] {
        state.transaction([&] {
            state.control_set("api_progress", checkpoint, json::dump(progress));
            state.control_erase("api_committed_row", checkpoint);
        });
    };
    while (pages_ < site.max_pages_per_run && kept_ < site.max_items_per_run && !visit.stopped()) {
        const auto cursor = progress.str("cursor");
        Response& response = got.response;
        if (!progress.has("body")) {
            // The request remains on the configured HTTPS endpoint. Headers are never sent on a redirect.
            if (!visit.ask(seed, api_url(seed, cursor), credential->headers, got)) return;
            if (!cursor.empty() && api_cursor_expired(api, response.status, response.body)) {
                progress = json::Value::object();
                persist();
                visit.refuse(seed.url, "api_cursor_reset", "the provider expired the cursor");
                return;
            }
            if (response.status != 200 || response.truncated) {
                visit.refuse(seed.url, "api_page_unavailable",
                             response.truncated ? "response exceeded the byte limit" : "HTTP " + std::to_string(response.status));
                return;
            }
            if (!credential->secret.empty() && response.body.find(credential->secret) != std::string::npos) {
                visit.refuse(seed.url, "api_response_refused", "response reflected its credential");
                return;
            }
            if (utf8_sanitize(response.body) != response.body) {
                visit.refuse(seed.url, "api_page_unreadable", "response is not UTF-8");
                return;
            }
            response.headers.clear();
            response.headers["content-type"] = "application/json";
        } else {
            response = {};
            response.status = 200;
            response.body = progress.str("body");
            response.headers["content-type"] = progress.str("type");
        }
        response.url = response.final_url = seed.url;
        ApiPage page;
        const auto zone = mapping.date_zone.empty() ? site.extraction.timezone : mapping.date_zone;
        try {
            page = api_page(seed, response.body, zone);
        } catch (const std::exception&) {
            visit.refuse(seed.url, "api_page_unreadable", "JSON rows or cursor do not match the recipe");
            return;
        }
        const auto& rows = page.rows;
        auto& next = page.next;
        const RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
        // Bind the compact checkpoint before staging rows. A legacy writer may advance
        // the page without updating the binding, so the cursor and body must still match.
        const auto row_binding = sha256_hex(cursor + "\n" + raw.sha256);
        if (progress.has("body") && progress.has("bound_page") && progress.str("row_binding") != row_binding) {
            visit.refuse(seed.url, "api_checkpoint_invalid", "saved cursor or response digest changed");
            return;
        }
        if (!progress.has("body") || progress.str("row_binding") != row_binding) {
            if (api.public_cursor || !api.children_path.empty() || api.pagination != "cursor") {
                progress.set("bound_page",true);
                state.control_set("api_evidence", raw.sha256, response.body);
            }
            progress.set("body", response.body);
            progress.set("type", raw.content_type);
            progress.set("row_binding", row_binding);
            persist();
        }
        ++pages_;
        visit.count("api_pages");
        visit.list_page();
        auto row_offset = progress.integer("row");
        if (const auto committed = state.control_get("api_committed_row", checkpoint))
            row_offset = std::max(row_offset, json::parse(*committed).as_int());
        if (row_offset < 0 || static_cast<size_t>(row_offset) > rows.size()) {
            visit.refuse(seed.url, "api_page_unreadable", "invalid saved row checkpoint");
            return;
        }
        auto offset = static_cast<size_t>(row_offset);
        for (; offset < rows.size() && kept_ < site.max_items_per_run && !visit.stopped(); ++offset) {
            if (record_missing(rows[offset], mapping)) {
                visit.count("api_missing_fields");
                continue;
            }
            auto event = row(visit, seed, rows[offset], seed.url, "API row does not match the mapping");
            if (!event) continue;
            bind_api_parent(*event, page, offset);
            if (spec.rules().public_paths_only && !site.allows_discord_public_url(event->url)) {
                visit.refuse(seed.url, spec.record_source + "_public_page_out_of_scope");
                continue;
            }
            visit.candidate();
            const auto key = site.site_id + ":" + event->key;
            const auto known = state.item(spec.watch_id, key);
            if (known && starts_with(known->content_sha256, "withdrawn:")) {
                visit.unchanged();
                continue;
            }
            auto read = content(visit, *event, "api");
            if (visit.keep(key, known, event->url, got, std::move(read), raw, *event,
                           [&] { state.control_set("api_committed_row", checkpoint, std::to_string(offset + 1)); }))
                visit.flush_after(++kept_);
        }
        if (offset < rows.size()) {
            progress.set("row", offset);
            persist();
            visit.count("api_pending_rows", static_cast<int>(rows.size() - offset));
            return;
        }
        const bool terminal = next.empty();
        if (api.max_stale_pages && !next.empty()) {
            // Re-reading a familiar first page is progress in a new walk. A newer
            // version may still be on a later page after a boundary shift or reset.
            if (!progress.has("recent")) progress.set("recent", json::Value::array());
            auto& recent = progress.find("recent")->as_array();
            const auto signature = sha256_hex(canonical_bytes(rows));
            const bool repeated = rows.empty() || std::ranges::any_of(recent, [&](const auto& digest) {
                return digest.as_string() == signature;
            });
            if (!repeated) {
                if (recent.size() >= 100) recent.erase(recent.begin());
                recent.emplace_back(signature);
            }
            const auto stale = repeated ? progress.integer("stale") + 1 : 0;
            progress.set("stale", stale);
            if (stale >= api.max_stale_pages) {
                visit.refuse(seed.url, "api_no_progress", "successive empty or repeated result sets");
                next.clear();
            }
        }
        const auto next_key = next.empty() ? "" : sha256_hex(next);
        if (!next.empty() && (next == cursor || seen.count(next_key) || seen.size() >= 10000)) {
            visit.refuse(seed.url, "api_cursor_exhausted", "cursor repeated or exceeded the traversal limit");
            next.clear();
        }
        for (const char* done : {"body", "type", "row", "row_binding"}) progress.erase(done);
        if (next.empty()) {
            progress = json::Value::object();
            persist();
            visit.count("api_walk_stopped");
            if (terminal) visit.count("api_terminal_page");
            return;
        }
        visit.count("api_continuations");
        progress.set("cursor", next);
        progress.find("seen")->push(next_key);
        seen.insert(next_key);
        persist();
    }
}

}  // namespace ghn
