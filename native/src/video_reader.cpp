#include "compat/video.hpp"
#include "source_readers.hpp"

#include <algorithm>
#include <climits>

#include "api.hpp"
#include "comments.hpp"
#include "video_channel.hpp"
#include "run_context.hpp"

namespace ghn {

struct SourceReaders::ChannelVideoBatch {
    Got got;
    RawBody raw;
    std::map<std::string, EventRecord> items;
};

bool SourceReaders::fetch_video_api(Run& run, const Site& site, const VideoChannelRecipe::VideoRecipe& plan,
                                    const std::string& endpoint, const std::string& query, Got& got,
                                    json::Array& rows) {
    got.gate = engine_.decisions_.gate(run.spec.record_source, url_host(endpoint), plan.terms_decision);
    if (!got.gate.ok || !got.gate.api_terms) {
        run.refuse(endpoint, got.gate.ok ? "api_terms_required" : got.gate.code, got.gate.detail);
        return false;
    }
    const auto credential = api_credential(plan.api);
    if (!credential) {
        run.refuse(endpoint, "api_credential_unavailable");
        return false;
    }
    Seed base;
    base.url = endpoint;
    base.api = plan.api;
    auto& response = got.response;
    if (!engine_.paced(run, site, endpoint + query, credential->headers, response, nullptr, got.gate, true, nullptr,
                       nullptr, 0, &base))
        return false;
    if (response.status != 200 || response.truncated) {
        run.refuse(endpoint, "api_page_unavailable",
                   response.truncated ? "response exceeded the byte limit" : "HTTP " + std::to_string(response.status));
        return false;
    }
    if (response.body.find(credential->secret) != std::string::npos || utf8_sanitize(response.body) != response.body) {
        run.refuse(endpoint, "api_response_refused", "video API response cannot be retained");
        return false;
    }
    try {
        auto document = json::parse(response.body);
        auto* items = document.find("items");
        if (!items || !items->is_array()) throw std::invalid_argument("invalid items array");
        rows = std::move(items->as_array());
    } catch (const std::exception&) {
        run.refuse(endpoint, "api_page_unreadable", "video enrichment response has an invalid shape");
        return false;
    }
    response.url = response.final_url = endpoint;
    response.headers = {{"content-type", "application/json"}};
    got.ok = true;
    return true;
}

std::optional<json::Value> SourceReaders::video_channel_info(Run& run, const Site& site,
                                                             const VideoChannelRecipe& recipe) {
    const auto& plan = *recipe.enrichment;
    auto gate = engine_.decisions_.gate(run.spec.record_source, url_host(plan.channels_url), plan.terms_decision);
    if (!gate.ok || !gate.api_terms) {
        run.refuse(plan.channels_url, gate.ok ? "api_terms_required" : gate.code, gate.detail);
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(run.video_channel_mu);
    const auto scope = video_channel_cache_scope(plan);
    const auto cutoff = engine_.pacer_.now() - plan.channel_cache_seconds;
    auto cached = [&](const std::string& channel) -> std::optional<json::Value> {
        const auto snapshot = engine_.state_.control_get(compat::video::channels, scope + channel);
        if (!snapshot) return std::nullopt;
        auto entry = json::parse(*snapshot);
        if (entry.find("fetched_at")->as_number() <= cutoff) return std::nullopt;
        return *entry.find("profile");
    };
    if (auto wanted = cached(recipe.channel_id)) return wanted;
    std::vector<std::string> ids{recipe.channel_id};
    for (const auto& peer : run.spec.sites) {
        if (ids.size() >= 50) break;
        for (const auto& seed : peer.seeds) {
            if (ids.size() >= 50) break;
            if (!seed.video_channel || seed.video_channel->channel_id == recipe.channel_id ||
                seed.video_channel->enrichment != recipe.enrichment)
                continue;
            if (!cached(seed.video_channel->channel_id)) ids.push_back(seed.video_channel->channel_id);
        }
    }
    Got got;
    json::Array rows;
    if (!fetch_video_api(run, site, plan, plan.channels_url,
                         "?part=snippet%2Cstatistics&id=" + join(ids, "%2C") + "&maxResults=50", got, rows))
        return std::nullopt;
    std::map<std::string, json::Value> profiles;
    for (const auto& row : rows) {
        const auto id = row.str("id");
        if (std::find(ids.begin(), ids.end(), id) != ids.end()) profiles.emplace(id, video_channel_profile(row));
    }
    const auto fetched = engine_.pacer_.now();
    engine_.state_.transaction([&] {
        for (const auto& id : ids) {
            auto entry = json::Value::object();
            entry.set("fetched_at", fetched);
            auto found = profiles.find(id);
            entry.set("profile", found == profiles.end() ? json::Value::object() : found->second);
            engine_.state_.control_set(compat::video::channels, scope + id, json::dump(entry));
        }
    });
    run.count(site, compat::video::channel_batches);
    auto wanted = profiles.find(recipe.channel_id);
    return wanted == profiles.end() ? json::Value::object() : wanted->second;
}

bool SourceReaders::fetch_channel_videos(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                                         const std::vector<std::string>& ids, int& batches, ChannelVideoBatch& batch) {
    const auto& plan = *recipe.enrichment;
    auto channel = video_channel_info(run, site, recipe);
    json::Array rows;
    if (!channel ||
        !fetch_video_api(run, site, plan, plan.videos_url,
                         "?part=snippet%2Cstatistics%2CrecordingDetails%2CcontentDetails&id=" + join(ids, "%2C"),
                         batch.got, rows)) {
        batches = 0;
        return false;
    }
    --batches;
    const auto& body = batch.got.response.body;
    batch.raw = {sha256_hex(body), batch.got.response.content_type(), body, run.spec.record_source};
    const double fetched = engine_.pacer_.now();
    for (const auto& row : rows) {
        const auto id = row.str("id");
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) continue;
        if (auto item = channel_video_record(row, *channel, recipe)) {
            item->fetched_at = fetched;
            batch.items.emplace(id, std::move(*item));
        }
    }
    run.count(site, compat::video::video_batches);
    return true;
}

bool SourceReaders::emit_channel_video(Run& run, const Site& site, const VideoChannelRecipe& recipe,
                                       const ChannelVideoBatch& batch, EventRecord& item,
                                       const std::optional<SeenItem>& known) {
    Comments(engine_).schedule_video_comments(run, site, recipe, item, known.has_value());
    Extracted extracted{item.title,
                        item.published,
                        "",
                        item.body,
                        item.language.empty() ? "und" : item.language,
                        item.language.empty() ? "undetermined" : "declared",
                        std::move(item.links),
                        {},
                        compat::video::videos};
    const auto scope = channel_video_scope(run.spec, recipe);
    return engine_.emit_extracted(run, site, compat::video::item_key + item.item_id, known, false, item.url, "",
                                  batch.got, std::move(extracted), batch.raw, "utf-8", &item, nullptr, nullptr,
                                  [&] { engine_.state_.finish_channel_video(scope, item.item_id, true); });
}

void SourceReaders::emit_channel_backlog(Run& run, const Site& site, const VideoChannelRecipe& recipe, int& emitted,
                                         int& batches) {
    const auto scope = channel_video_scope(run.spec, recipe);
    while (batches && emitted < site.max_items_per_run &&
           !(engine_.options_.cancelled && engine_.options_.cancelled())) {
        const auto ids = engine_.state_.due_channel_videos(scope, engine_.pacer_.now(),
                                                           std::min(50, site.max_items_per_run - emitted));
        if (ids.empty()) break;
        ChannelVideoBatch batch;
        if (!fetch_channel_videos(run, site, recipe, ids, batches, batch)) break;
        const int previous = emitted;
        for (const auto& id : ids) {
            if (engine_.options_.cancelled && engine_.options_.cancelled()) break;
            auto found = batch.items.find(id);
            if (found == batch.items.end()) {
                engine_.state_.finish_channel_video(scope, id, false);
                continue;
            }
            const auto known = engine_.state_.item(run.spec.watch_id, compat::video::item_key + id);
            if (emit_channel_video(run, site, recipe, batch, found->second, known)) {
                ++emitted;
                run.count(site, compat::video::enriched_backlog);
            }
        }
        if (emitted > previous && !engine_.options_.stage_items) {
            std::lock_guard<std::mutex> guard(run.mu);
            run.raw.push_back(std::move(batch.raw));
        }
        if (engine_.options_.on_items && engine_.options_.stage_items && emitted / 2000 > previous / 2000)
            engine_.flush(run);
    }
}

void SourceReaders::emit_channel_feed(Run& run, const Site& site, const Seed& seed, int& emitted, int& video_batches) {
    const auto& spec = run.spec;
    const auto& recipe = *seed.video_channel;
    const auto video_scope = channel_video_scope(spec, recipe);
    const auto key = sha256_hex(spec.watch_id + "\n" + spec.digest + "\n" + site.site_id + "\n" + seed.url);
    const auto page_key = compat::video::page_key + key;
    const auto saved = engine_.state_.control_get(compat::video::atom_pending, key);
    auto progress = saved ? json::parse(*saved) : json::Value::object();
    Got got;
    if (!progress.has("body")) {
        Headers headers;
        if (const auto held = engine_.state_.page(page_key); held && held->response_url == seed.url) {
            if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
            if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
        }
        got = engine_.get(run, site, seed.url, headers, true);
        if (!got.ok) return;
        if (got.response.status == 304) {
            if (headers.empty() || got.response.truncated || !direct_response(got.response, seed.url))
                run.refuse(seed.url, "list_unavailable", "HTTP 304 without a completed feed for the effective URL");
            else
                run.count(site, "list_not_modified");
            return;
        }
        if (got.response.status != 200 || got.response.truncated) {
            run.refuse(seed.url, "list_unavailable",
                       got.response.truncated ? "feed exceeded the byte limit"
                                              : "HTTP " + std::to_string(got.response.status));
            return;
        }
        if (utf8_sanitize(got.response.body) != got.response.body) {
            run.refuse(seed.url, "list_unreadable", "video channel feed is not UTF-8");
            return;
        }
        progress.set("fetched_at", engine_.pacer_.now());
    } else {
        const auto final_url = progress.str("final_url");
        auto source = engine_.decisions_.gate(spec.record_source, url_host(seed.url), site.terms_decision);
        got.gate = engine_.decisions_.gate(spec.record_source, url_host(final_url), site.terms_decision);
        const auto& refusal = source.ok ? got.gate : source;
        if (!refusal.ok) {
            run.refuse(seed.url, refusal.code, refusal.detail);
            return;
        }
        got.overridden = progress.find("overridden")->as_bool();
        if (got.overridden && !got.gate.robots_override) {
            run.refuse(seed.url, "robots_disallowed", "the saved feed used a robots override");
            return;
        }
        got.response.url = seed.url;
        got.response.final_url = final_url;
        got.response.status = 200;
        got.response.body = progress.str("body");
        for (const auto* name : {"content-type", "etag", "last-modified"})
            if (auto value = progress.str(name); !value.empty()) got.response.headers[name] = value;
    }

    const auto& response = got.response;
    const RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
    ChannelFeed feed;
    try {
        feed = channel_feed_records(response.body, recipe);
    } catch (const std::invalid_argument& error) {
        run.refuse(seed.url, "list_unreadable", error.what());
        return;
    }
    auto& rows = feed.rows;
    if (!progress.has("body")) {
        if (feed.malformed_ids) run.count(site, "invalid_video_id", feed.malformed_ids);
        if (feed.other_channels) run.count(site, "outside_video_channel", feed.other_channels);
        if (feed.repeated_ids) run.count(site, "repeated_video_id", feed.repeated_ids);
        progress.set("body", response.body);
        progress.set("final_url", response.final_url);
        progress.set("overridden", got.overridden);
        progress.set("content-type", response.header("content-type"));
        if (direct_response(response, seed.url)) {
            progress.set("validator_url", seed.url);
            progress.set("etag", response.header("etag"));
            progress.set("last-modified", response.header("last-modified"));
        }
        engine_.state_.control_set(compat::video::atom_pending, key, json::dump(progress));
    }
    {
        std::lock_guard<std::mutex> guard(run.mu);
        ++run.list_pages;
    }
    run.count(site, "list_pages");
    bool stored_atom = false;
    size_t offset = static_cast<size_t>(progress.integer("row"));
    while (offset < rows.size() && emitted < site.max_items_per_run) {
        if (engine_.options_.cancelled && engine_.options_.cancelled()) break;
        const auto start = offset;
        const int previous = emitted;
        const auto end =
            std::min(rows.size(), offset + static_cast<size_t>(std::min(50, site.max_items_per_run - emitted)));
        std::vector<std::string> ids;
        std::vector<bool> was_enriched(end - start);
        if (recipe.enrichment) {
            const double now = engine_.pacer_.now();
            for (size_t i = start; i < end; ++i) {
                const auto& row = rows[i];
                const auto work =
                    engine_.state_.queue_channel_video(video_scope, row.item_id, channel_video_signature(row), now);
                was_enriched[i - start] = work.enriched;
                if (work.due >= 0 && work.due <= now) ids.push_back(row.item_id);
            }
        }
        ChannelVideoBatch batch;
        const bool enriched =
            video_batches > 0 && !ids.empty() && fetch_channel_videos(run, site, recipe, ids, video_batches, batch);
        bool stored_video = false;
        for (; offset < end && !(engine_.options_.cancelled && engine_.options_.cancelled()); ++offset) {
            auto& event = rows[offset];
            {
                std::lock_guard<std::mutex> guard(run.mu);
                ++run.candidates;
            }
            const auto item_key = (recipe.layout ? "video:" : compat::video::item_key) + event.item_id;
            const auto known = engine_.state_.item(spec.watch_id, item_key);
            const auto richer = batch.items.find(event.item_id);
            if (richer != batch.items.end()) {
                if (emit_channel_video(run, site, recipe, batch, richer->second, known)) {
                    ++emitted;
                    stored_video = true;
                }
                continue;
            }
            if (enriched && std::find(ids.begin(), ids.end(), event.item_id) != ids.end())
                engine_.state_.finish_channel_video(video_scope, event.item_id, false);
            Comments(engine_).schedule_video_comments(run, site, recipe, event, known.has_value());
            if (was_enriched[offset - start]) continue;
            if (known && starts_with(known->content_sha256, compat::video::legacy_video)) continue;
            if (!recipe.layout && !recipe.enrichment && known) {
                auto prior = engine_.state_.channel_video(video_scope, event.item_id);
                if (prior && prior->enriched) continue;
            }
            event.fetched_at = progress.find("fetched_at")->as_number();
            Extracted extracted{event.title,
                                event.published,
                                "",
                                event.body,
                                "und",
                                "undetermined",
                                std::move(event.links),
                                {},
                                recipe.layout ? "video_channel" : compat::video::atom};
            if (engine_.emit_extracted(run, site, item_key, known, false, event.url, "", got, std::move(extracted), raw,
                                       "utf-8", &event)) {
                ++emitted;
                stored_atom = true;
            }
        }
        if (stored_video && !engine_.options_.stage_items) {
            std::lock_guard<std::mutex> guard(run.mu);
            run.raw.push_back(std::move(batch.raw));
        }
        if (engine_.options_.on_items && engine_.options_.stage_items && emitted / 2000 > previous / 2000)
            engine_.flush(run);
    }
    if (offset < rows.size()) {
        progress.set("row", offset);
        engine_.state_.control_set(compat::video::atom_pending, key, json::dump(progress));
        run.count(site, "deferred", static_cast<int>(rows.size() - offset));
    } else {
        engine_.state_.transaction([&] {
            const bool bound = progress.str("validator_url") == seed.url;
            engine_.state_.save_page(page_key, bound ? response.header("etag") : "",
                                     bound ? response.header("last-modified") : "", raw.sha256, engine_.pacer_.now(),
                                     bound ? seed.url : "");
            engine_.state_.control_set(compat::video::atom_pending, key, "{}");
            auto window = json::Value::array();
            for (const auto& item : rows)
                window.push(item.item_id);
            engine_.state_.control_set(compat::video::atom_window, video_scope, json::dump(window));
        });
    }
    if (stored_atom && !engine_.options_.stage_items) {
        std::lock_guard<std::mutex> guard(run.mu);
        run.raw.push_back(raw);
    }
}

}  // namespace ghn
