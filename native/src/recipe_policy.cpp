#include "recipe_policy.hpp"

#include <algorithm>
#include "api.hpp"
#include "artifact_policy.hpp"
#include "compat/boards.hpp"
#include "compat/messages.hpp"
#include "compat/posts.hpp"
#include "compat/events.hpp"
#include "policy.hpp"
#include "registry.hpp"
#include "rx.hpp"
#include "url.hpp"

namespace ghn {
using json::Value;

namespace {
bool flag(const Value& capabilities, const char* name) {
    const auto* value = capabilities.find(name);
    return value && value->is_bool() && value->as_bool();
}

const char* dependency(const Reader& reader, const Value& capabilities) {
    const auto& service = reader.requires_service;
    if (service.capability && !flag(capabilities, service.capability)) return service.refusal;
    return nullptr;
}

const char* document_refusal(const Site& site, const Value& capabilities) {
    if (!site.document_config_sha256.empty()) {
        if (!flag(capabilities, "read_document")) return "recipe_requires_document_worker";
        if (const auto* loaded = capabilities.find("document_policy_digests")) {
            const auto& policies = loaded->as_array();
            if (std::find(policies.begin(), policies.end(), Value(site.document_config_sha256)) == policies.end())
                return "document_policy_unavailable";
        }
    }
    return nullptr;
}
}  // namespace

json::Array available_seed_kinds(const Value& capabilities) {
    json::Array result;
    for (const auto& reader : reader_registry())
        if (!dependency(reader, capabilities)) result.emplace_back(reader.seed);
    return result;
}

const char* original_storage_refusal(const Spec& spec, bool raw_store) {
    if (raw_store) return nullptr;
    if (spec.edition_sites() == EditionSites::mixed) return "mixed_pages_require_raw_store";
    if (artifacts::needs_originals(spec)) return "artifact_requires_raw_store";
    return nullptr;
}

const char* recipe_capability_refusal(const Spec& spec, const Value& capabilities, bool mission) {
    if (!mission && spec.wants_board_origin() && !flag(capabilities, compat::boards::standing_origin))
        return compat::boards::origin_required;
    const bool media = flag(capabilities, "watch_media") || (mission && flag(capabilities, "mission_media_admissions"));
    const bool live_directory = spec.output().replay_only_api() && !flag(capabilities, compat::messages::structured);
    for (const auto& site : spec.sites) {
        if (site.grounding && !flag(capabilities, "grounding")) return "recipe_requires_grounding_worker";
        if (site.dynamic && !flag(capabilities, "dynamic")) return "recipe_requires_native_browser";
        if (site.render_html && !flag(capabilities, "render_html")) return "recipe_requires_browser_worker";
        if (site.via_tor && !flag(capabilities, "tor")) return "recipe_requires_tor";
        if (site.attended_browser && !flag(capabilities, "attended_browser")) return "recipe_requires_attended_browser";
        if (const auto* why = document_refusal(site, capabilities)) return why;
        if (site.references && site.references->cited_by && !flag(capabilities, "search_seeds"))
            return "recipe_requires_search_worker";
        if (site.media.capture && !media) return "recipe_requires_media_admissions";
        if (site.media.pictures && site.media.pictures->reading && !flag(capabilities, "read_pictures"))
            return "recipe_requires_picture_reader";
        if (site.first_alert && site.first_alert->maritime && !flag(capabilities, "first_alert_maritime"))
            return compat::events::need_worker;
        for (const auto& seed : site.seeds) {
            const auto* reader = reader_for(seed.kind);
            if (!reader) return "recipe_requires_legacy_seed";
            if (const auto* reason = dependency(*reader, capabilities)) return reason;
            if (live_directory && seed.api) return compat::messages::replay_only;
        }
        if (live_directory && !std::all_of(site.hosts.begin(), site.hosts.end(), directory_host))
            return compat::messages::requires_allowlist;
    }
    return nullptr;
}

RecipeRouteChecks check_recipe_routes(const Spec& spec, const Decisions& decisions) {
    RecipeRouteChecks result;
    for (const auto& site : spec.sites) {
        for (size_t i = 0; i < site.seeds.size(); ++i) {
            const auto& seed = site.seeds[i];
            auto refuse = [&](json::Value& refusals, const char* target, const std::string& reason) {
                auto row = json::Value::object();
                row.set("site_id", site.site_id);
                row.set("seed", i + 1);
                row.set("target", target);
                row.set("reason", reason);
                refusals.push(std::move(row));
            };
            auto check = [&](const std::string& url, const std::string& decision, const char* target, bool api) {
                const auto gate = decisions.gate(spec.record_source, url_host(url), decision);
                if (!gate.ok || (api && !gate.api_terms))
                    refuse(result.seed_refusals, target, gate.ok ? "api_terms_required" : gate.code);
            };
            auto credential = [&](const std::string& binding, const char* target) {
                if (!read_api_secret(binding)) refuse(result.credential_refusals, target, "api_credential_unavailable");
            };
            const bool credentialed_feed = site.first_alert && !site.first_alert->credential_env.empty();
            check(seed.url, site.terms_decision, "seed",
                  seed.api || seed.atproto_stream || seed.mtproto || credentialed_feed);
            if (site.publisher_comments && site.publisher_comments->json) {
                const auto& comments = *site.publisher_comments->json;
                if ((i == 0 && !comments.host.empty()) || (comments.host.empty() && !comments.terms_decision.empty()))
                    check(comments.host.empty() ? seed.url : "https://" + comments.host,
                          comments.terms_decision.empty() ? site.terms_decision : comments.terms_decision,
                          "publisher_comments", false);
            }
            if (seed.api) credential(seed.api->credential_env, "seed");
            if (credentialed_feed) credential(site.first_alert->credential_env, "seed");
            if (seed.atproto_stream)
                check(seed.atproto_stream->profile_url, seed.atproto_stream->profile_terms_decision, "profile", true);
            if (!seed.video_channel) continue;
            const auto& atom = *seed.video_channel;
            if (const auto& comments = atom.comments) {
                check(comments->threads_url, comments->terms_decision, "comment_threads", true);
                if (comments->reply_pages_per_visit > 0)
                    check(comments->replies_url, comments->terms_decision, "comment_replies", true);
                credential(comments->api.credential_env, "comments");
            }
            if (const auto& enrichment = atom.enrichment) {
                check(enrichment->videos_url, enrichment->terms_decision, "videos", true);
                check(enrichment->channels_url, enrichment->terms_decision, "channels", true);
                credential(enrichment->api.credential_env, "enrichment");
            }
        }
    }
    return result;
}

bool recipe_needs_worker(const Spec& spec, const Value& capabilities) {
    return std::ranges::any_of(spec.sites, [&](const Site& site) {
        if ((site.grounding && !flag(capabilities, "grounding")) ||
            (site.references && site.references->cited_by && !flag(capabilities, "search_seeds")) ||
            (site.render_html && !flag(capabilities, "render_html")) ||
            (site.attended_browser && !flag(capabilities, "attended_browser")) ||
            (site.first_alert && site.first_alert->maritime && !flag(capabilities, "first_alert_maritime")) ||
            document_refusal(site, capabilities))
            return true;
        return std::ranges::any_of(site.seeds, [&](const Seed& seed) {
            const auto* reader = reader_for(seed.kind);
            return reader && reader->requires_service.worker && dependency(*reader, capabilities);
        });
    });
}

MissionLeadScope mission_lead_scope(const Spec& spec, const std::string& site_id, const std::string& url,
                                    bool capture) {
    if (url.size() > 4096) return {nullptr, "invalid_lead"};
    const auto parsed = url_split(url);
    const auto host = parsed.hostname();
    const auto site = std::find_if(spec.sites.begin(), spec.sites.end(), [&](const Site& candidate) {
        return candidate.site_id == site_id && candidate.allows(host);
    });
    if (site != spec.sites.end() && capture &&
        (!site->cookies.empty() || !site->session_headers.empty() || site->attended_browser))
        return {nullptr, "capture_requires_public_site"};
    const bool standard_port = parsed.port() < 0 || (parsed.scheme == "https" && parsed.port() == 443) ||
                               (parsed.scheme == "http" && parsed.port() == 80);
    if (site == spec.sites.end() || !standard_port || parsed.netloc.find('@') != std::string::npos ||
        (parsed.scheme != "https" && parsed.scheme != "http"))
        return {nullptr, "lead_out_of_scope"};
    if (site->public_archive()) {
        if (!site->allows_public_url(url)) return {nullptr, "lead_out_of_scope"};
    } else if (!site->stop.empty()) {
        const auto target = site->scope_url(url);
        if (std::any_of(site->stop.begin(), site->stop.end(),
                        [&](const auto& pattern) { return Regex(pattern).search(target).has_value(); }))
            return {nullptr, "lead_out_of_scope"};
    }
    if (!site->seeds.empty() && site->seeds.front().ranked_chart && url != site->seeds.front().url)
        return {nullptr, "lead_out_of_scope"};
    return {&*site, nullptr};
}

void limit_response_capture(Spec& spec, long long max_bytes, double seconds) {
    spec.max_body_bytes = std::min<long long>(spec.max_body_bytes, max_bytes);
    spec.timeout_seconds = std::min(spec.timeout_seconds, seconds);
    spec.max_redirects = 0;
    spec.pace.max_retries = 0;
    for (auto& site : spec.sites)
        if (site.pace) site.pace->max_retries = 0;
    spec.publisher_limits.reset();
    for (auto& site : spec.sites) {
        site.page_identity = PageIdentity::site_key;
        site.grounding.reset();
        site.media.capture = false;
        site.render_html = false;
        site.document_config_sha256.clear();
    }
}

void limit_mission_sites(Spec& spec, const std::string& id, const Value* leads) {
    spec.watch_id = "mission-" + id;
    for (auto& site : spec.sites) {
        site.revisit_after_seconds.clear();
        site.adaptive_revisit = {};
    }
    if (leads) {
        for (auto& site : spec.sites) {
            if (site.seeds.front().ranked_chart) {
                if (std::none_of(leads->as_array().begin(), leads->as_array().end(), [&](const auto& lead) {
                        return lead.str("site_id") == site.site_id && lead.str("url") == site.seeds.front().url;
                    }))
                    site.seeds.clear();
                continue;
            }
            site.seeds.clear();
            site.owner_post.reset();
            site.first_alert.reset();
            for (const auto& lead : leads->as_array()) {
                if (site.site_id != lead.str("site_id")) continue;
                Seed seed;
                seed.kind = "item";
                seed.url = lead.str("url");
                site.seeds.push_back(std::move(seed));
            }
        }
        std::erase_if(spec.sites, [](const Site& site) { return site.seeds.empty(); });
    }
}

bool native_stream_watch(const Spec& spec) {
    if (spec.edition_sites() != EditionSites::none || spec.sites.empty()) return false;
    return std::all_of(spec.sites.begin(), spec.sites.end(), [](const Site& site) {
        if (site.render_html || !site.document_config_sha256.empty() || site.grounding || site.owner_post ||
            site.conversation || site.media.capture || !site.cookies.empty())
            return false;
        if (site.first_alert) return site.first_alert->edit_stream.has_value();
        return !site.seeds.empty() && std::all_of(site.seeds.begin(), site.seeds.end(),
                                                  [](const Seed& seed) { return seed.atproto_stream.has_value(); });
    });
}

bool single_site_http(const Spec& spec) {
    if (spec.sites.size() != 1 || spec.sites.front().keeps_discovery_url() ||
        spec.output().extension == RecordExtension::channel_feed)
        return false;
    const auto& site = spec.sites.front();
    if (site.render_html || !site.document_config_sha256.empty() || site.grounding || site.conversation ||
        site.owner_post || site.first_alert || site.media.capture || !site.cookies.empty() ||
        !site.session_headers.empty() || site.attended_browser || site.via_tor || site.references)
        return false;
    return std::all_of(site.seeds.begin(), site.seeds.end(), [](const Seed& seed) {
        return seed.kind == "item" || seed.kind == "list" || seed.kind == "feed";
    });
}

bool standing_http_batch(const Spec& spec) {
    return !spec.sites.empty() && spec.edition_sites() == EditionSites::none &&
           std::all_of(spec.sites.begin(), spec.sites.end(), [](const Site& site) {
               if (site.render_html || !site.document_config_sha256.empty() || site.grounding || site.owner_post ||
                   site.first_alert || site.media.capture || site.attended_browser || site.via_tor || site.references)
                   return false;
               return !site.seeds.empty() && std::all_of(site.seeds.begin(), site.seeds.end(), [](const Seed& seed) {
                   return seed.kind == "item" || seed.kind == "list" || seed.kind == "feed" || seed.kind == "records" ||
                          seed.kind == "index";
               });
           });
}

// This checks checkpoint compatibility. Current permissions and approvals are checked separately.
bool standing_revision_allowed(const Spec& previous_spec, const Spec& spec) {
    if (previous_spec.owner() != spec.owner() || previous_spec.stream_shards != spec.stream_shards ||
        !previous_spec.same_page_identities(spec))
        return false;
    auto prior_sites = *previous_spec.canonical_value.find("sites");
    auto revised_sites = *spec.canonical_value.find("sites");
    if (prior_sites.size() == revised_sites.size()) {
        for (size_t index = 0; index < spec.sites.size(); ++index) {
            auto& before = prior_sites.as_array()[index];
            auto& after = revised_sites.as_array()[index];
            const auto& route = spec.sites[index].owner_post;
            if (!route || !route->comments || before.str("site_id") != after.str("site_id")) continue;
            const auto& admitted = previous_spec.sites[index].hosts;
            const auto& comments = *route->comments;
            auto& hosts = after.find("hosts")->as_array();
            std::erase_if(hosts, [&](const auto& host) {
                const auto name = host.as_string();
                return std::find(admitted.begin(), admitted.end(), name) == admitted.end() &&
                       (name == url_host(comments.list_url) || name == url_host(comments.replies_url) ||
                        name == url_host(comments.permalink));
            });
        }
    }
    // The evidence, growth and attachment options leave source navigation and checkpoint identity intact.
    for (auto* sites : {&prior_sites, &revised_sites})
        for (auto& site : sites->as_array()) {
            site.erase("media");
            site.erase("document_config_sha256");
            if (auto* conversation = site.find("conversation"))
                for (const auto* option : {"retain_origin_evidence", "follow_growth_seconds", "growth_reads_per_run"})
                    conversation->erase(option);
            if (auto* posts = site.find("owner_post")) posts->erase("comments");
            if (auto* owner_post = site.find(compat::posts::field)) owner_post->erase("comments");
        }
    return prior_sites == revised_sites;
}

}  // namespace ghn
