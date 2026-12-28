#include "compat/video.hpp"
#include "video_config.hpp"
#include "spec.hpp"
#include <algorithm>

#include "rx.hpp"
#include "spec_checks.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
using strict::Model;
using strict::refuse;

namespace {
void check_video_endpoint(const std::string& endpoint, const std::string& where) {
    const auto url = url_split(endpoint);
    if (endpoint.size() > 4096 || url.scheme != "https" || url.has_query || url.has_fragment ||
        public_http_host(endpoint).empty())
        refuse(where, "video API endpoints must be credential-free HTTPS URLs without query parameters");
}

VideoChannelRecipe::VideoRecipe read_video_enrichment(const json::Value& raw, const std::string& where,
                                                      json::Value& out) {
    Model m(raw, where);
    VideoChannelRecipe::VideoRecipe recipe;
    recipe.videos_url = m.str("videos_url", "", true);
    recipe.channels_url = m.str("channels_url", "", true);
    recipe.terms_decision = m.str("terms_decision", "");
    check_video_endpoint(recipe.videos_url, where + ".videos_url");
    check_video_endpoint(recipe.channels_url, where + ".channels_url");
    recipe.channel_cache_seconds = m.integer("channel_cache_seconds", 86400, 60, 30 * 86400);
    recipe.batches_per_run = m.integer("batches_per_run", 4, 1, 100);
    const auto* api = m.get("api");
    if (!api) refuse(where, "video enrichment requires API settings");
    json::Value api_out;
    recipe.api = read_api(*api, where + ".api", recipe.videos_url, api_out);
    if (recipe.api.quota_scope.empty() || recipe.api.credential_env.empty() || !recipe.api.cursor_path.empty())
        refuse(where, "video enrichment requires a quota and header credential and uses ID batches");
    m.put("api", std::move(api_out));
    m.finish();
    out = m.out();
    return recipe;
}

VideoCommentsRecipe read_video_comments(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    VideoCommentsRecipe recipe;
    recipe.threads_url = m.str("threads_url", "", true);
    recipe.replies_url = m.str("replies_url", "", true);
    recipe.terms_decision = m.str("terms_decision", "");
    check_video_endpoint(recipe.threads_url, where + ".threads_url");
    check_video_endpoint(recipe.replies_url, where + ".replies_url");
    recipe.offsets_seconds = m.ints("offsets_seconds", {3600, 21600, 86400});
    if (const auto* offsets = raw.find("offsets_seconds"))
        for (const auto& value : offsets->as_array())
            if (value.as_int() < 0 || value.as_int() > 30 * 86400)
                refuse(where, "comment offset is outside the supported range");
    if (recipe.offsets_seconds.empty() || recipe.offsets_seconds.size() > 32 ||
        !std::is_sorted(recipe.offsets_seconds.begin(), recipe.offsets_seconds.end()) ||
        recipe.offsets_seconds.front() < 0 || recipe.offsets_seconds.back() > 30 * 86400)
        refuse(where, "comment offsets must be ordered and within 30 days");
    if (m.get("priority")) recipe.priority = m.boolean("priority", false);
    recipe.pages_per_visit = m.integer("pages_per_visit", recipe.priority ? 20 : 5, 1, 100);
    recipe.reply_pages_per_visit = m.integer("reply_pages_per_visit", recipe.priority ? 20 : 5, 0, 100);
    recipe.videos_per_run = m.integer("videos_per_run", 10, 1, 500);
    recipe.backfill_seconds = m.integer("backfill_seconds", 172800, 0, 30 * 86400);
    recipe.items_per_run = m.integer("items_per_run", 500, 1, 10000);
    const auto* api = m.get("api");
    if (!api) refuse(where, "comment collection requires API settings");
    json::Value api_out;
    recipe.api = read_api(*api, where + ".api", recipe.threads_url, api_out);
    if (recipe.api.quota_scope.empty() || recipe.api.credential_env.empty() ||
        recipe.api.cursor_path != "nextPageToken" || recipe.api.cursor_parameter != "pageToken")
        refuse(where, "comments need a quota, header credential and video page token mapping");
    m.put("api", std::move(api_out));
    m.finish();
    out = m.out();
    return recipe;
}

}  // namespace

void read_channel_feed(Model& m, Seed& s, bool v2) {
    const auto& where = m.where();
    if (const auto* recipe = m.get(compat::video::atom)) {
        if (!v2 || s.kind != compat::video::atom)
            refuse(where + compat::video::location, "requires a watch/2 video channel seed");
        Model atom(*recipe, where + compat::video::location);
        VideoChannelRecipe channel_config{
            atom.str("channel_id", "", true), atom.str("canonical_origin", "", true), {}, {}};
        static const Regex channel("\\A[A-Za-z0-9_-]{1,128}\\z");
        if (!channel.search(channel_config.channel_id)) refuse(where, "invalid video channel ID");
        const auto endpoint = url_split(s.url);
        const auto origin = url_split(channel_config.canonical_origin);
        if (endpoint.scheme != "https" || public_http_host(s.url).empty() || endpoint.has_fragment ||
            origin.scheme != "https" || public_http_host(channel_config.canonical_origin).empty() ||
            (!origin.path.empty() && origin.path != "/") || origin.has_query || origin.has_fragment)
            refuse(where, "video channel requires an HTTPS feed URL and canonical origin");
        if (const auto* comments = atom.get("comments")) {
            json::Value comment_out;
            channel_config.comments = read_video_comments(*comments, atom.where() + ".comments", comment_out);
            atom.put("comments", std::move(comment_out));
        }
        if (const auto* enrichment = atom.get("enrichment")) {
            json::Value enrichment_out;
            channel_config.enrichment =
                read_video_enrichment(*enrichment, atom.where() + ".enrichment", enrichment_out);
            atom.put("enrichment", std::move(enrichment_out));
        }
        atom.finish();
        m.put(compat::video::atom, atom.out());
        s.video_channel = std::move(channel_config);
    }
    if (s.kind == compat::video::atom && !s.video_channel) refuse(where, "missing channel feed settings");
}

void check_video_endpoints(const Site& s, const Seed& seed, const std::string& w) {
    if (seed.video_channel && seed.video_channel->comments) {
        const auto& plan = *seed.video_channel->comments;
        if (!s.allows(url_host(plan.threads_url)) || !s.allows(url_host(plan.replies_url)))
            refuse(w, "video comment endpoint hosts must be listed under sites.hosts");
    }
    if (seed.video_channel && seed.video_channel->enrichment) {
        const auto& plan = *seed.video_channel->enrichment;
        if (!s.allows(url_host(plan.videos_url)) || !s.allows(url_host(plan.channels_url)))
            refuse(w, "video enrichment endpoint hosts must be listed under sites.hosts");
    }
}
}  // namespace ghn
