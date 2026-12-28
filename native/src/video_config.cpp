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

VideoFeedLayout read_layout(Model& atom) {
    VideoFeedLayout out;
    out.field_namespace = atom.str("namespace", "", true);
    out.video_field = atom.str("video_field", "videoId");
    out.channel_field = atom.str("channel_field", "channelId");
    static const Regex local(R"(\A[A-Za-z_][A-Za-z0-9_.-]{0,127}\z)");
    static const Regex uri(R"(\A[A-Za-z][A-Za-z0-9+.-]*:[^\s]{1,512}\z)");
    if (!uri.search(out.field_namespace) || !local.search(out.video_field) || !local.search(out.channel_field) ||
        out.channel_field == out.video_field)
        refuse(atom.where(), "set a namespace URI and distinct local video and channel element names");
    out.video_path = atom.str("video_path", "", true);
    out.channel_path = atom.str("channel_path", "", true);
    const auto path = [&](const std::string& url, const std::string& placeholder) {
        if (url.size() > 2048 || !url.starts_with("/") || url.starts_with("//") ||
            url.find(placeholder) == std::string::npos ||
            replace_all(url, placeholder, "").find_first_of("{}\\#\r\n\t ") != std::string::npos)
            refuse(atom.where(), "use an origin-relative path with the " + placeholder + " placeholder");
    };
    path(out.video_path, "{video}");
    path(out.channel_path, "{channel}");
    return out;
}
}  // namespace

std::string VideoChannelRecipe::identity() const {
    if (!layout) return channel_id;
    return url_origin(canonical_origin) + "/" + channel_id;
}

void read_channel_feed(Model& m, Seed& s, bool v2) {
    const auto& where = m.where();
    const bool mapped = s.kind == "video_channel";
    const std::string key = mapped ? s.kind : compat::video::atom;
    if (const auto* recipe = m.get(key)) {
        if (!v2 || s.kind != key) refuse(where + "." + key, "requires a watch/2 video channel seed");
        Model atom(*recipe, where + "." + key);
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
        if (mapped) channel_config.layout = read_layout(atom);
        if (!mapped) {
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
        }
        atom.finish();
        m.put(key, atom.out());
        s.video_channel = std::move(channel_config);
    }
    if (s.kind == key && !s.video_channel) refuse(where, "missing channel feed settings");
}

void check_video_endpoints(const Site& s, const Seed& seed, const std::string& w) {
    if (seed.video_channel && seed.video_channel->layout &&
        (!s.allows(public_http_host(seed.url)) || !s.allows(public_http_host(seed.video_channel->canonical_origin))))
        refuse(w, "list the video feed and canonical origins under sites.hosts");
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
