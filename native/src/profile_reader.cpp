#include "profile_reader.hpp"

#include <algorithm>

#include "forum.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "records.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "url.hpp"

namespace ghn::ai {
namespace {
bool contains(const json::Value& policy, const char* key, const std::string& value) {
    const auto* list = policy.find(key);
    return list && list->is_array() && std::ranges::find(list->as_array(), json::Value(value)) != list->as_array().end();
}
bool matches(const std::vector<std::string>& rules, const std::string& url) {
    return std::ranges::any_of(rules, [&](const auto& rule) { return Regex(rule).search(url).has_value(); });
}
}  // namespace

void install_reader(RunnerPages::Settings& settings, const json::Value& profile, const json::Value& recipe) {
    const auto& config = *profile.find("native_reader");
    const auto* raw = config.find("site");
    const auto id = profile.str("profile_id"), host = profile.str("host");
    if (!raw || !raw->is_object()) strict::refuse(id, "missing native_reader.site");
    auto site = *raw;
    site.set("site_id", id);
    auto parsed = spec_from_value(fields({{"schema", "ghimera.watch/2"}, {"watch_id", "question"},
        {"title", "question"}, {"record_source", config.str("source")}, {"schedule", "0 0 1 1 *"}, {"sites", json::Array{site}}}));
    auto& reader = parsed.sites.front();
    if (std::ranges::find(reader.hosts, host) == reader.hosts.end() || settings.readers.contains(host))
        strict::refuse(id, "expected one reader for each declared host");
    const auto* policy = recipe.find("research");
    if (!policy) strict::refuse(id, "requires a research policy");
    if (!reader.document_config_sha256.empty()) {
        const auto* doc = recipe.find("document_extraction");
        if (!doc || !doc->is_object() || record::digest(record::read("DocumentExtractionConfig", *doc)) != reader.document_config_sha256)
            strict::refuse(id, "document_config_sha256 must match the approved document_extraction policy");
    }
    if (reader.media.pictures && reader.media.pictures->reading)
        strict::refuse(id, "configure research image analysis under visuals, or run picture reading in a bounded mission");
    for (const auto& seed : reader.seeds) {
        if (seed.records) {
            const std::string mime = seed.records->format == "csv" ? "text/csv" : "application/json";
            if (!contains(*policy, "content_types", mime)) strict::refuse(id, "requires research.content_types to include " + mime);
        }
        if (seed.kind == "feed" || seed.kind == "sitemap") {
            bool approved = false;
            if (settings.feeds.is_object()) {
                const auto& f = settings.feeds;
                const bool format = seed.kind == "sitemap" ? contains(f, "formats", "sitemap") :
                    contains(f, "formats", "rss") || contains(f, "formats", "atom") || contains(f, "formats", "json_feed");
                for (const auto& type : f.find("content_types")->as_array())
                    approved |= format && contains(*policy, "content_types", type.as_string());
                if (seed.attachments && !f.find("include_attachments")->as_bool()) strict::refuse(id, "feed attachments are disabled");
            }
            if (!approved) strict::refuse(id, "enable " + seed.kind + " in source_feeds and approve its MIME type in research.content_types");
        }
    }
    settings.readers.emplace(host, std::move(reader));
}

const Seed* seed_at(const Site& site, const std::string& url) {
    for (const auto& seed : site.seeds) if (url_defrag(seed.url) == url_defrag(url)) return &seed;
    return nullptr;
}
bool stopped(const Site& site, const std::string& url) { return matches(site.stop, url); }

void select_leads(const Site& site, KeptPage& page) {
    const auto* seed = seed_at(site, page.url);
    const bool listing = seed && seed->kind != "item";
    std::erase_if(page.links, [&](const auto& link) {
        return stopped(site, link.url) || (listing && !site.follow.empty() &&
               !matches(site.follow, link.url) && !matches(site.paginate, link.url));
    });
    if (site.max_links_per_page && page.links.size() > static_cast<size_t>(site.max_links_per_page))
        page.links.resize(site.max_links_per_page);
}

// Interpret the original response, including when replayed from a checkpoint.
// This adapter owns no transport, scheduler, model or persistent state.
bool read_rows(const Site& site, const RunnerPages::Settings& settings, const std::string& type, KeptPage& page) {
    const auto* seed = seed_at(site, page.url);
    const bool records = seed && seed->records;
    if (!records && (!site.thread || (seed && seed->kind != "item"))) return false;
    if (page.raw.size() > static_cast<size_t>(settings.extraction.integer("max_input_bytes", 16 << 20)))
        throw PageRefused("bound_exceeded", "source exceeds extraction.max_input_bytes");
    json::Array rows;
    std::set<std::string> ids, seen;
    const auto limit = static_cast<size_t>(site.max_items_per_run);
    const auto max_links = static_cast<size_t>(settings.extraction.integer("max_links", 200));
    const auto max_chars = settings.extraction.integer("max_text_chars", 100000);
    long long used = 0, omitted = 0;
    auto link = [&](const auto& url, const auto& title) {
        if (url.empty() || !seen.insert(url).second) return;
        if (page.links.size() >= max_links) ++omitted;
        else page.links.push_back({url, title, 0});
    };
    auto add = [&](const std::string& id, const std::string& text, const std::string& url, json::Array parents) {
        if (id.empty() || !ids.insert(id).second) throw PageRefused("extraction_failed", "missing or duplicate row identity");
        used += py_len(text) + (rows.empty() ? 0 : 2);
        if (used > max_chars) throw PageRefused("bound_exceeded", "rows exceed extraction.max_text_chars");
        if (!rows.empty()) page.text += "\n\n";
        page.text += text;
        rows.push_back(fields({{"id", id}, {"text", text}, {"source_sha256", page.sha256}, {"parents", parents}, {"url", url}}));
    };
    std::string encoding = "utf-8";
    if (records) {
        const auto& mapping = *seed->records;
        if (type != (mapping.format == "csv" ? "text/csv" : "application/json"))
            throw PageRefused("content_type_unwanted", "response type differs from the records mapping");
        for (const auto& row : records_of(page.raw, mapping)) {
            if (rows.size() == limit) break;
            if (record_missing(row, mapping)) continue;
            const auto item = read_record(row, mapping, "UTC", seed->url);
            json::Array parents;
            if (item.thread.is_object() && !item.thread.str("parent_id").empty()) parents.push_back(item.thread.str("parent_id"));
            add(item.key, item.body.empty() ? item.title : item.body, item.url, std::move(parents));
            link(item.url, item.title);
            for (const auto& url : item.links) link(url, item.title);
        }
    } else {
        if (type != "text/html" && type != "application/xhtml+xml") return false;
        const auto thread = recipe_forum(site)->read(decode_body(page.raw, page.response.str("content_type")), page.url, "UTC");
        page.title = thread.title;
        for (const auto& post : thread.posts) {
            if (rows.size() == limit) break;
            json::Array parents;
            for (const auto& id : post.reply_ids) parents.push_back(id);
            add(post.key, post.text, post.permalink, std::move(parents));
            for (const auto& url : post.links) link(url, post.key);
        }
    }
    if (py_strip(page.text).empty()) throw PageRefused("extraction_failed", "no readable rows matched the site mapping");
    if (page.title.empty()) page.title = page.url;
    page.language = "und";
    page.about.set("extracted", fields({{"native_rows", std::move(rows)}}));
    page.parse = fields({{"schema", "chimera.extraction-evidence/1"}, {"source_sha256", page.sha256}, {"source_url", page.url},
        {"text_sha256", sha256_hex(page.text)}, {"config_digest", settings.extraction_sha256.empty() ? sha256_hex(site.site_id) : settings.extraction_sha256},
        {"parser_revision", records ? "ghimera-native/records" : "ghimera-native/thread"}, {"encoding", encoding},
        {"decode_replacements", 0}, {"selection", "profile"}, {"profile_id", site.site_id}, {"locators", json::Array{}},
        {"missing_fields", json::Array{}}, {"declared_language", {}}, {"language_confidence", 0.0}, {"language_margin", 0.0},
        {"language_sample_chars", 0}, {"language_hint_disagrees", false}, {"raw_markdown_sha256", sha256_hex(page.text)}, {"omitted_links", omitted}});
    select_leads(site, page);
    return true;
}
}  // namespace ghn::ai
