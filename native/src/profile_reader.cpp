#include "profile_reader.hpp"

#include <algorithm>

#include "api.hpp"
#include "api_page.hpp"
#include "forum.hpp"
#include "discovery_links.hpp"
#include "listing.hpp"
#include "picture_ability.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "records.hpp"
#include "registry.hpp"
#include "page_collector.hpp"
#include "source_feeds.hpp"
#include "strict.hpp"
#include "url.hpp"

namespace ghn::ai {
namespace {
bool contains(const json::Value& policy, const char* key, const std::string& value) {
    const auto* list = policy.find(key);
    return list && list->is_array() &&
           std::ranges::find(list->as_array(), json::Value(value)) != list->as_array().end();
}
}  // namespace

void validate_reader(const Site& site, const json::Value& raw, const std::string& where) {
    using strict::refuse;
    std::set<std::string> urls;
    for (const auto& seed : site.seeds) {
        if (reader_for(site, seed)->research == ResearchInput::dedicated_only)
            refuse(where, seed.kind + " requires a dedicated collector and cannot be read as a research page");
        if (seed.api &&
            (!seed.api->credential_env.empty() || (!seed.api->cursor_path.empty() && !seed.api->public_cursor) ||
             !seed.api->quota_scope.empty() || !seed.api->quota_error_path.empty()))
            refuse(where, "use a bounded mission for a credentialed, private-cursor or metered API");
        if (!site.allows(url_host(seed.url)) || !urls.insert(url_defrag(seed.url)).second)
            refuse(where, "research seeds need distinct URLs on declared hosts");
    }
    if (raw.has("render_html") && !site.dynamic)
        refuse(where + ".render_html", "research rendering requires a dynamic listing");
    static const std::set<std::string> supported{"robots",
                                                 "render_html",
                                                 "dynamic",
                                                 "hosts",
                                                 "seeds",
                                                 "extraction",
                                                 "comments",
                                                 "abilities",
                                                 "max_pages_per_run",
                                                 "max_items_per_run",
                                                 "revisit_after_seconds",
                                                 "discovery_depth",
                                                 "adaptive_revisit",
                                                 "follow",
                                                 "stop",
                                                 "paginate",
                                                 "max_links_per_page",
                                                 "thread",
                                                 "document_config_sha256",
                                                 "media",
                                                 "conversation"};
    for (const auto& [key, _] : raw.members())
        if (!supported.contains(key)) refuse(where + "." + key, "cannot be applied by the research page reader");
    if (const auto* robots = raw.find("robots"))
        for (const auto& [key, _] : robots->members())
            if (key != "crawl_delay")
                refuse(where + ".robots." + key, "set access decisions independently in the research policy");
    if (site.conversation && site.conversation->retain_origin_evidence)
        refuse(where, "restricted forum metadata requires a dedicated collector");
    if (site.thread && !site.thread->comments_url.empty())
        refuse(where, "use a bounded mission for a separate forum comments endpoint");
}

void install_reader(RunnerPages::Settings& settings, const json::Value& profile, const json::Value& recipe) {
    const auto& config = *profile.find("native_reader");
    const auto* raw = config.find("site");
    const auto id = profile.str("profile_id"), host = profile.str("host");
    if (!raw || !raw->is_object()) strict::refuse(id, "missing native_reader.site");
    auto site = *raw;
    site.set("site_id", id);
    auto parsed = spec_from_value(fields({{"schema", "ghimera.watch/2"},
                                          {"watch_id", "question"},
                                          {"title", "question"},
                                          {"record_source", config.str("source")},
                                          {"schedule", "0 0 1 1 *"},
                                          {"sites", json::Array{site}}}));
    auto& reader = parsed.sites.front();
    validate_reader(reader, *raw, id);
    if (std::ranges::find(reader.hosts, host) == reader.hosts.end() || settings.readers.contains(host))
        strict::refuse(id, "expected one reader for each declared host");
    const auto* policy = recipe.find("research");
    if (!policy) strict::refuse(id, "requires a research policy");
    if (reader.dynamic && (!recipe.has("browser") || recipe.find("browser")->str("engine") != "devtools"))
        strict::refuse(id, "dynamic listing requires a sealed devtools browser policy");
    if (!reader.document_config_sha256.empty()) {
        const auto* doc = recipe.find("document_extraction");
        if (!doc || !doc->is_object()) strict::refuse(id, "requires document_extraction");
        const auto policy_record = record::read("DocumentExtractionConfig", *doc);
        if (record::digest(policy_record) != reader.document_config_sha256 &&
            policy_record.str("reader_sha256") != reader.document_config_sha256)
            strict::refuse(id, "document_config_sha256 must match the approved document_extraction policy");
    }
    if (reader.media.pictures && reader.media.pictures->reading)
        strict::refuse(id,
                       "configure research image analysis under visuals, or run picture reading in a bounded mission");
    for (const auto& seed : reader.seeds) {
        const auto input = reader_for(reader, seed)->research;
        if (input == ResearchInput::structured || (reader.thread && reader.thread->json && seed.kind == "item")) {
            const std::string mime = seed.records && seed.records->format == "csv" ? "text/csv" : "application/json";
            if (!contains(*policy, "content_types", mime))
                strict::refuse(id, "requires research.content_types to include " + mime);
        }
        if (input == ResearchInput::feed) {
            bool approved = false;
            if (settings.feeds.is_object()) {
                const auto& f = settings.feeds;
                for (const auto& type : f.find("content_types")->as_array())
                    approved |= permits_feed(f, seed.kind, type.as_string()) &&
                                contains(*policy, "content_types", type.as_string());
                if (seed.attachments && !f.find("include_attachments")->as_bool())
                    strict::refuse(id, "feed attachments are disabled");
            }
            if (!approved)
                strict::refuse(id, "enable " + seed.kind +
                                       " in source_feeds and approve its MIME type in research.content_types");
        }
    }
    settings.readers.emplace(host, std::move(reader));
}

const Seed* seed_at(const Site& site, const std::string& url) {
    for (const auto& seed : site.seeds)
        if (url_defrag(seed.url) == url_defrag(url)) return &seed;
    for (const auto& seed : site.seeds)
        if (public_continuation(seed, url)) return &seed;
    return nullptr;
}
bool stopped(const Site& site, const std::string& url) {
    return PageNavigation(site).stopped(url);
}

void select_leads(const Site& site, KeptPage& page, const std::set<std::string>& navigation_links) {
    const auto* seed = seed_at(site, page.url);
    const bool listing = seed && seed->kind != "item";
    const PageNavigation navigation(site);
    const bool index = page.parsed_as == "source_feed" && page.parse.str("format") == "sitemap" &&
                       page.parse.find("entries")->size() &&
                       page.parse.find("entries")->as_array().front().str("role") == "feed";
    std::set<std::string> seen;
    std::erase_if(page.links, [&](const auto& link) {
        if (navigation.stopped(link.url)) return true;
        if (!site.discovery_depth) return listing && !navigation.selected(link.url);
        if (!is_authored_http_url(link.url) || !navigation_query(link.url) || !site.allows(url_host(link.url)) ||
            !seen.insert(link.url).second)
            return true;
        if (index || navigation_links.contains(link.url) || archive_path(link.url))
            return url_origin(link.url) != url_origin(page.url);
        return !navigation.selected(link.url);
    });
    if (site.max_links_per_page && page.links.size() > static_cast<size_t>(site.max_links_per_page))
        page.links.resize(site.max_links_per_page);
}

// Interpret the original response, including when replayed from a checkpoint.
// This adapter owns no transport, scheduler, model or persistent state.
bool read_rows(const Site& site, const RunnerPages::Settings& settings, const std::string& type, KeptPage& page,
               const ApiProgress& progress) {
    const auto* seed = seed_at(site, page.url);
    const bool records = seed && seed->records;
    const bool listing = seed && seed->kind == "json";
    if (!records && !listing && (!site.conversation || (seed && seed->kind != "item"))) return false;
    if (page.raw.size() > static_cast<size_t>(settings.extraction.integer("max_input_bytes", 16 << 20)))
        throw PageRefused("bound_exceeded", "source exceeds extraction.max_input_bytes");
    json::Array rows, media;
    auto positions = [&](const std::string& id, const std::vector<MediaPosition>& found) {
        for (const auto& position : found) {
            if (media.size() >= static_cast<size_t>(site.media.max_positions)) break;
            media.push_back(fields({{"url", position.url},
                                    {"kind", position.kind},
                                    {"source_sha256", page.sha256},
                                    {"ordinal", position.ordinal},
                                    {"parent", id}}));
        }
    };
    std::set<std::string> ids, seen;
    const auto limit = static_cast<size_t>(
        site.conversation ? std::min(site.max_items_per_run, site.conversation->max_posts) : site.max_items_per_run);
    const auto max_links = static_cast<size_t>(settings.extraction.integer("max_links", 200));
    const auto max_chars = settings.extraction.integer("max_text_chars", 100000);
    long long used = 0, omitted = 0;
    auto link = [&](const auto& url, const auto& title) {
        if (url.empty() || !seen.insert(url).second) return;
        if (page.links.size() >= max_links)
            ++omitted;
        else
            page.links.push_back({url, title, 0});
    };
    auto add = [&](const std::string& id, const std::string& text, const std::string& url, json::Array parents) {
        if (id.empty() || !ids.insert(id).second)
            throw PageRefused("extraction_failed", "missing or duplicate row identity");
        used += py_len(text) + (rows.empty() ? 0 : 2);
        if (used > max_chars) throw PageRefused("bound_exceeded", "rows exceed extraction.max_text_chars");
        if (!rows.empty()) page.text += "\n\n";
        page.text += text;
        rows.push_back(
            fields({{"id", id}, {"text", text}, {"source_sha256", page.sha256}, {"parents", parents}, {"url", url}}));
    };
    std::string encoding = "utf-8", next_page;
    bool deferred = false;
    if (listing) {
        if (type != "application/json") throw PageRefused("content_type_unwanted", "the mapped API requires JSON");
        auto list = read_api_listing(page.raw, page.url, seed->links);
        page.title = seed->title;
        for (const auto& row : list.entries) {
            if (rows.size() == limit) break;
            add(row.relation + ":" + row.locator, row.title + " " + row.content + " " + row.observed, row.url, {});
            link(row.url, row.title);
        }
    } else if (records) {
        const auto& mapping = *seed->records;
        if (type != (mapping.format == "csv" ? "text/csv" : "application/json"))
            throw PageRefused("content_type_unwanted", "response type differs from the records mapping");
        ApiPage batch;
        const auto zone = mapping.date_zone.empty() ? site.extraction.timezone : mapping.date_zone;
        if (seed->api) {
            batch = api_page(*seed, page.raw, zone);
            if (!batch.next.empty()) next_page = api_url(*seed, batch.next);
        } else
            batch.rows = records_of(page.raw, mapping);
        size_t offset = 0;
        for (const auto& row : batch.rows) {
            const auto index = offset++;
            if (rows.size() == limit) {
                if (seed->api && seed->api->public_cursor)
                    throw PageRefused("bound_exceeded", "API page exceeds the approved row limit");
                break;
            }
            if (record_missing(row, mapping)) continue;
            auto item = read_record(row, mapping, zone, seed->url);
            bind_api_parent(item, batch, index);
            json::Array parents;
            if (item.thread.is_object() && !item.thread.str("parent_id").empty())
                parents.push_back(item.thread.str("parent_id"));
            add(item.key, item.body.empty() ? item.title : item.body, item.url, std::move(parents));
            if (site.media.capture) positions(item.key, row_media(item.url, site.media, item.links));
            if (url_defrag(item.url) != url_defrag(page.url) && url_defrag(item.url) != url_defrag(seed->url))
                link(item.url, item.title);
            for (const auto& url : item.links)
                link(url, item.title);
        }
        if (!next_page.empty() && progress && !progress(batch.rows)) {
            deferred = true;
            ++omitted;
        }
    } else {
        if (site.thread && site.thread->json ? type != "application/json"
                                             : (type != "text/html" && type != "application/xhtml+xml"))
            throw PageRefused("content_type_unwanted", "response type differs from forum mapping");
        const auto described = site.thread ? recipe_forum(site) : nullptr;
        const auto& reader = described ? *described : forum_adapter(site.conversation->dialect);
        const auto thread = reader.read(decode_body(page.raw, page.response.str("content_type")), page.url,
                                        site.extraction.timezone, false, &site.media);
        page.title = thread.title;
        for (const auto& post : thread.posts) {
            if (rows.size() == limit) break;
            json::Array parents;
            for (const auto& id : post.reply_ids)
                parents.push_back(id);
            if (parents.empty())
                for (auto parent : post.replies_to)
                    parents.push_back(std::to_string(parent));
            positions(post.key, post.media);
            add(post.key, post.text, post.permalink, std::move(parents));
            for (const auto& url : post.links)
                link(url, post.key);
        }
    }
    if (seed && seed->api && seed->api->public_cursor && rows.empty() && !next_page.empty()) {
        if (static_cast<long long>(page.raw.size()) > max_chars)
            throw PageRefused("bound_exceeded", "empty API continuation exceeds text budget");
        page.text = page.raw;
    }
    if (py_strip(page.text).empty())
        throw PageRefused("extraction_failed", "no readable rows matched the site mapping");
    if (page.title.empty()) page.title = page.url;
    page.language = site.extraction.language.empty() ? "und" : site.extraction.language;
    page.about.set("extracted", rows.empty() ? json::Value::object() : fields({{"native_rows", std::move(rows)}}));
    if (!media.empty()) page.about.find("extracted")->set("media_positions", media);
    page.parse = fields(
        {{"schema", "chimera.extraction-evidence/1"},
         {"source_sha256", page.sha256},
         {"source_url", page.url},
         {"text_sha256", sha256_hex(page.text)},
         {"config_digest", settings.extraction_sha256.empty() ? sha256_hex(site.site_id) : settings.extraction_sha256},
         {"parser_revision", listing   ? "ghimera-native/json"
                             : records ? "ghimera-native/records"
                                       : "ghimera-native/thread"},
         {"encoding", encoding},
         {"decode_replacements", 0},
         {"selection", "profile"},
         {"profile_id", site.site_id},
         {"locators", json::Array{}},
         {"missing_fields", json::Array{}},
         {"declared_language", {}},
         {"language_confidence", 0.0},
         {"language_margin", 0.0},
         {"language_sample_chars", 0},
         {"language_hint_disagrees", false},
         {"raw_markdown_sha256", sha256_hex(page.text)},
         {"omitted_links", omitted}});
    select_leads(site, page);
    if (!next_page.empty()) std::erase_if(page.links, [&](const auto& link) { return link.url == next_page; });
    if (!deferred && !next_page.empty() && next_page != page.url && max_links && !stopped(site, next_page)) {
        page.links.insert(page.links.begin(), {next_page, "", 0});
        const auto cap =
            site.max_links_per_page ? std::min(max_links, static_cast<size_t>(site.max_links_per_page)) : max_links;
        if (page.links.size() > cap) page.links.resize(cap);
    }
    return true;
}
}  // namespace ghn::ai
