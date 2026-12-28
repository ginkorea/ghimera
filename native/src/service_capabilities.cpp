#include "service_capabilities.hpp"

#include "compat/boards.hpp"
#include "compat/events.hpp"
#include "compat/messages.hpp"
#include "compat/mtproto.hpp"
#include "compat/posts.hpp"
#include "compat/records.hpp"
#include "compat/video.hpp"
#include "documents.hpp"
#include "item.hpp"
#include "recipe_policy.hpp"
#include "registry.hpp"
#include "worker.hpp"

namespace ghn {

const char* parallel_setting(StandingQueue queue) {
    switch (queue) {
    case StandingQueue::per_watch:
        return "parallel_outlet_standing";
    case StandingQueue::disjoint_seeds:
        return compat::boards::parallel;
    case StandingQueue::exclusive:
        return nullptr;
    }
    return nullptr;
}

json::Value collection_capabilities(const CollectionOptions& o, bool text_streams, const Worker* worker,
                                    const docs::Documents* documents) {
    json::Value capabilities = json::Value::object();
    const bool searches = (!o.search.empty() && o.replay.empty()) || (worker && worker->supports("ground_search"));
    capabilities.set("api", "ghimera.collection/1");
    capabilities.set("configurations", json::Array{"ghimera.watch/1", "ghimera.watch/2", "ghimera.watch/3"});
    capabilities.set("modes", json::Array{"mission", "standing"});
    const bool mtproto = o.replay.empty() && worker && worker->supports(compat::mtproto::poll);
    capabilities.set("jetstream", text_streams);
    capabilities.set("jetstream_shards", text_streams);
    capabilities.set("jetstream_shared_preflight", text_streams);
    capabilities.set(compat::records::channel, mtproto);
    capabilities.set("navigation",
                     json::Array{"links", "pagination", "backfill", "revisits", "conversations", "sitemaps"});
    capabilities.set("message_rows", true);
    capabilities.set(compat::messages::pages, true);
    capabilities.set(compat::messages::messages, true);
    capabilities.set(compat::messages::replies, true);
    capabilities.set(compat::messages::pagination, true);
    capabilities.set(compat::messages::structured, !o.replay.empty());
    capabilities.set("outputs", json::Array{item_schema()});
    capabilities.set("deferred_mission_start", true);
    capabilities.set("ranked_html", true);
    capabilities.set("mission_recipe_rounds", true);
    capabilities.set("mission_site_promotion", true);
    capabilities.set("workload_metrics", true);
    capabilities.set("parallel_standing", o.parallel_standing);
    capabilities.set("parallel_standing_sources", o.parallel_standing_sources);
    capabilities.set("checkpoint_standing_on_stop", o.checkpoint_standing_on_stop);
    capabilities.set("standing_slots", o.standing_slots);
    capabilities.set(parallel_setting(StandingQueue::per_watch), o.parallel_outlet_standing());
    capabilities.set(parallel_setting(StandingQueue::disjoint_seeds), o.parallel_board_standing);
    capabilities.set("parallel_private_mission", o.parallel_standing && o.parallel_standing_sources);
    capabilities.set("video_channel", true);
    capabilities.set("video_comment_daily_cap", o.video_comment_daily_cap);
    capabilities.set(compat::video::comment_visits, true);
    capabilities.set(compat::video::priority_comment_visits, true);
    capabilities.set(compat::video::comment_daily_cap, o.video_comment_daily_cap);
    capabilities.set(compat::video::video_enrichment, true);
    capabilities.set("single_hop_capture", true);
    capabilities.set("private_original_response", true);
    capabilities.set("mission_site_resolution", true);
    capabilities.set("configuration_preflight", true);
    capabilities.set("profiles", "ghimera.profiles/1");
    capabilities.set(compat::boards::standing_origin, o.standing_board_origin());
    capabilities.set("conditional_original_response", true);
    capabilities.set("recover_unobserved_captures", true);
    capabilities.set("capture_revalidation_history", true);
    capabilities.set("watch_requests", !o.watch_request_sources.empty());
    capabilities.set("grounding", searches);
    const bool renders = !o.browser.empty() || (worker && worker->supports("render"));
    capabilities.set("render_html", renders);
    capabilities.set("dynamic", !o.browser.empty());
    capabilities.set("search_seeds", searches);
    capabilities.set("seeds", available_seed_kinds(capabilities));
    json::Array hooks;
    for (const auto& rule : ability_registry())
        hooks.emplace_back(rule.name);
    capabilities.set("registered_abilities", std::move(hooks));
    capabilities.set("attended_browser", (!o.attended_browser.empty() && o.replay.empty()) ||
                                             (worker && worker->supports("attended_page")));
    capabilities.set("tor", !o.tor_proxy.empty());
    for (const char* name :
         {"thread_recipes", "sessions", "explore", "read_linked", "keep", "crawl_delay", "json_feed",
          "ordinary_sitemaps", "render_when_needed", "selector_health", "open_web_search", "references"})
        capabilities.set(name, true);
    const bool worker_reads = worker && worker->supports("read_document");
    capabilities.set("read_document", worker_reads || documents);
    if (!worker_reads || worker->document_policy_digests()) {  // an older worker does not say which policies it has
        auto policies = worker_reads ? *worker->document_policy_digests() : json::Array{};
        if (documents) policies.push_back(documents->digest());
        if (worker_reads || documents) capabilities.set("document_policy_digests", std::move(policies));
    }
    capabilities.set("read_pictures", documents && documents->reads_pictures());
    capabilities.set("watch_media", !o.media_admissions.empty());
    capabilities.set("mission_media_admissions", o.mission_media_admissions);
    capabilities.set("publisher_articles", true);
    capabilities.set("publisher_extraction_profiles", true);
    capabilities.set("publisher_comment_profiles", true);
    capabilities.set("publisher_html_comments", true);
    capabilities.set("publisher_comment_pagination", true);
    capabilities.set("publisher_json_comments", true);
    capabilities.set("publisher_comment_revisits", true);
    capabilities.set("publisher_render_html", renders);
    capabilities.set("list_query_pagination", true);
    capabilities.set("publisher_run_limits", true);
    capabilities.set("owner_post", true);
    capabilities.set("owner_post_comments", true);
    capabilities.set(compat::posts::field, true);
    capabilities.set(compat::posts::comments, true);
    capabilities.set("first_alert_http", true);
    capabilities.set("first_alert_pageviews", true);
    capabilities.set(compat::events::supported, true);
    capabilities.set("first_alert_aircraft", true);
    capabilities.set("first_alert_maritime", o.replay.empty() && worker && worker->supports(compat::events::window));
    capabilities.set("publisher_refresh", o.reload_decisions);
    capabilities.set("publisher_refresh_preview", o.reload_decisions);
    capabilities.set("publisher_extraction_refresh", o.reload_decisions);
    capabilities.set("publisher_pdf",
                     (documents && documents->reads_pdf()) || (worker && worker->supports("publisher_pdf")));
    auto native = json::Value::array();
    if (o.detect_languages) native.push("detect_language");
    if (documents) native.push("read_document");
    if (documents && documents->reads_pdf()) native.push("pdf_text");
    if (!o.search.empty() && o.replay.empty()) native.push("ground_search");
    if (!o.browser.empty() && o.replay.empty()) native.push("render");
    if (!o.attended_browser.empty() && o.replay.empty()) native.push("attended_page");
    capabilities.set("native_operations", std::move(native));
    json::Value ops = json::Value::array();
    if (worker)
        for (const auto& op : worker->ops())
            ops.push(op);
    capabilities.set("worker_operations", ops);
    capabilities.set("worker_state", o.worker.empty() ? "unconfigured" : worker ? "ready" : "recovering");
    return capabilities;
}

}  // namespace ghn
