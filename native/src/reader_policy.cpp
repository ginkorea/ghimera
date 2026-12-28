#include "compat/records.hpp"
#include "compat/mtproto.hpp"
#include "compat/streams.hpp"
#include "compat/video.hpp"
#include "compat/messages.hpp"
#include "reader_policy.hpp"
#include "record_contract.hpp"

#include <algorithm>

#include "atproto_stream.hpp"
#include "publisher.hpp"
#include "publisher_state.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"
#include "video_channel.hpp"

namespace ghn {

bool plain_article_source(const Spec& spec, const Site& site) {
    return !site.keeps_discovery_url() && spec.output().tracks_articles();
}

static bool activity_watch(const Site& site) {
    return site.first_alert && (site.first_alert->pageviews || site.first_alert->edit_stream);
}

ReaderPolicy::ReaderPolicy(const Site& site)
    : public_paths(site.public_archive()), ranked(!site.seeds.empty() && site.seeds.front().ranked_chart.has_value()),
      public_scope(public_paths || ranked || site.keeps_discovery_url() || site.owner_post || site.elsewhere ||
                   site.first_alert || site.render_html),
      declared_agent(public_paths || activity_watch(site) || (site.first_alert && site.first_alert->movement)),
      record_response(!site.first_alert), robots_limit(activity_watch(site) ? 512 * 1024 : 0) {}

// Discovery and acquisition must apply the same source-specific limits to a recorded decision.
void ReaderPolicy::constrain(Gate& gate, const Site& site, const RunnerOptions& options, bool attachment) const {
    if (public_paths || !options.allow_robots_override || site.render_html || options.response_only)
        gate.robots_override = false;
    if (public_paths || ranked || options.watch_request_max_items > 0 || attachment || site.render_html ||
        options.response_only)
        gate.api_terms = false;
}

const char* ReaderPolicy::response_refusal(const Site& site, const Response& response) const {
    if (!public_paths || response.status != 200) return nullptr;
    const auto type = response.content_type();
    if (type == "text/html" || type == "application/xhtml+xml") return nullptr;
    return site.public_pages == PublicPages::directory ? compat::messages::requires_html
                                                       : "public_message_html_required";
}

bool ReaderPolicy::allows(Visit& visit, const std::string& url) const {
    const auto& site = visit.site;
    if (public_paths) {
        const auto access = site.public_page_access(url);
        if (access != PublicPageAccess::allowed ||
            (site.public_pages == PublicPages::directory && !directory_host(url_host(url)) && !visit.replaying())) {
            visit.refuse(url,
                         site.public_pages == PublicPages::directory ? compat::messages::page_access
                                                                     : "public_message_page_out_of_scope",
                         access == PublicPageAccess::excluded ? "excluded by site stop rules" : "");
            return false;
        }
    }
    if (ranked && std::any_of(site.stop.begin(), site.stop.end(),
                              [&](const auto& pattern) { return Regex(pattern).search(url).has_value(); })) {
        visit.refuse(url, "out_of_scope", "chart URL matches a site stop rule");
        return false;
    }
    return true;
}

bool item_access_refused(const Site& site, const std::string& url, const Response& response) {
    // Public Café article lookups may give a members-only result for one item.
    return response.status == 401 && site.owner_post && site.owner_post->kind == "cafe" &&
           response.content_type() == "application/json" &&
           starts_with(url, site.owner_post->article_url.substr(0, site.owner_post->article_url.find('{')));
}

bool matches_legacy_item(const Spec& spec, const Extracted& ex, const EventRecord* event, const SeenItem& known) {
    const bool matches_channel_video =
        event && spec.output().extension == RecordExtension::channel_feed &&
        (starts_with(known.content_sha256, compat::video::legacy_comment) ||
         starts_with(known.content_sha256, compat::video::legacy_video)) &&
        (!event->item_id.empty() && known.content_sha256 == video_legacy_fingerprint(*event));
    const bool matches_atproto = event && ex.method == "jetstream" &&
                                 starts_with(known.content_sha256, compat::streams::item_key) &&
                                 known.content_sha256 == compat::streams::item_key + atproto_writer_digest(*event);
    const bool matches_mtproto = event && ex.method == compat::records::channel &&
                                 known.content_sha256 == compat::mtproto::item_key + event->revision;
    return matches_channel_video || matches_atproto || matches_mtproto;
}

std::string observation_scope(const Spec& spec, const Site& site, const Extracted& ex) {
    if (ex.method == "jetstream") return atproto_state_watch(spec, site);
    if (publisher_comment_method(ex.method)) return publisher_comment_state_watch(spec.watch_id);
    return spec.watch_id;
}

}  // namespace ghn
