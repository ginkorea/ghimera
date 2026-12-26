#include "source_feeds.hpp"

#include <libxml/parser.h>
#include <libxml/tree.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>

#include "html.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "references.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using json::Array;
using json::Value;

namespace {

const std::set<std::string> kXml{"application/rss+xml", "application/atom+xml", "application/xml", "text/xml"}, kJson{"application/feed+json", "application/json"};
constexpr const char* kAtom = "http://www.w3.org/2005/Atom";
constexpr const char* kSitemap = "http://www.sitemaps.org/schemas/sitemap/0.9";

void must(bool holds, const char* why) { if (!holds) throw std::invalid_argument(why); }

std::vector<std::string> texts(const Value& from, const char* key) {
    std::vector<std::string> out;
    if (const auto* list = from.find(key); list && list->is_array()) for (const auto& one : list->as_array()) out.push_back(one.as_string());
    return out;
}
bool holds(const std::vector<std::string>& list, const std::string& one) { return std::find(list.begin(), list.end(), one) != list.end(); }

struct Entries {
    const Value& policy;
    Array all;
    void add(const std::string& base, const std::string& observed, const std::string& title, const std::string& content = "", const std::string& date = "", const std::string& id = "",
             bool feed = false, const Value& relation = {}, const Value& locator = {}) {
        must(static_cast<long long>(all.size()) < policy.integer("max_entries"), "the feed has more entries than source_feeds.max_entries");
        all.push_back(fields({{"role", feed ? "feed" : "document"}, {"base_url", base}, {"observed_url", observed}, {"title", title}, {"content", content}, {"declared_date", date}, {"declared_id", id},
                              {"api_relation", relation}, {"api_locator", locator}}));
    }
};
struct Read {
    std::string format, title, language;
    Array entries;
};

// ── XML ──

std::string own_text(xmlNode* n) {  // of the element and what is in it, without comments
    std::string out;
    for (auto* c = n->children; c; c = c->next) {
        if ((c->type == XML_TEXT_NODE || c->type == XML_CDATA_SECTION_NODE) && c->content) out += reinterpret_cast<const char*>(c->content);
        else if (c->type == XML_ELEMENT_NODE) out += own_text(c);
    }
    return out;
}

// The words of a piece of HTML, one space between its parts.
std::string plain(const std::string& html) {
    if (py_strip(html).empty()) return "";
    const HtmlDoc doc(html);
    std::vector<std::string> parts;
    const std::function<void(xmlNode*)> walk = [&](xmlNode* n) {
        for (; n; n = n->next) {
            if ((n->type == XML_TEXT_NODE || n->type == XML_CDATA_SECTION_NODE) && n->content) {
                if (auto said = py_strip(reinterpret_cast<const char*>(n->content)); !said.empty()) parts.push_back(std::move(said));
            } else if (n->type == XML_ELEMENT_NODE && tag_of(n) != "script" && tag_of(n) != "style") walk(n->children);
        }
    };
    walk(doc.root());
    return join(parts, " ");
}

bool named(const xmlNode* n, const char* name, const char* space = "") {
    return n->type == XML_ELEMENT_NODE && xmlStrEqual(n->name, reinterpret_cast<const xmlChar*>(name)) && std::string(n->ns ? reinterpret_cast<const char*>(n->ns->href) : "") == space;
}
std::vector<xmlNode*> children(xmlNode* of, const char* name, const char* space = "") {
    std::vector<xmlNode*> out;
    for (auto* c = of->children; c; c = c->next) if (named(c, name, space)) out.push_back(c);
    return out;
}
xmlNode* child(xmlNode* of, const char* name, const char* space = "") {
    const auto all = children(of, name, space);
    return all.empty() ? nullptr : all.front();
}
std::string text(xmlNode* of, const char* name, const char* space = "") {
    auto* found = child(of, name, space);
    return found ? py_strip(own_text(found)) : "";
}
std::string attribute(xmlNode* n, const char* name, const char* fallback = "", const char* space = nullptr) {
    auto* value = space ? xmlGetNsProp(n, reinterpret_cast<const xmlChar*>(name), reinterpret_cast<const xmlChar*>(space)) : xmlGetNoNsProp(n, reinterpret_cast<const xmlChar*>(name));
    const std::unique_ptr<xmlChar, decltype(xmlFree)> held(value, xmlFree);
    return value ? reinterpret_cast<const char*>(value) : fallback;
}
std::string atom_text(xmlNode* of, const char* name) {
    auto* found = child(of, name, kAtom);
    if (!found) return "";
    const auto type = attribute(found, "type", "text");
    if (type == "html") return plain(own_text(found));
    if (type != "xhtml") return py_strip(own_text(found));
    std::vector<std::string> parts;
    const std::function<void(xmlNode*)> walk = [&](xmlNode* n) {
        for (; n; n = n->next)
            if (n->type == XML_TEXT_NODE || n->type == XML_CDATA_SECTION_NODE) {
                if (auto said = py_strip(reinterpret_cast<const char*>(n->content)); !said.empty()) parts.push_back(std::move(said));
            } else if (n->type == XML_ELEMENT_NODE) walk(n->children);
    };
    walk(found->children);
    return join(parts, " ");
}

std::string base_of(const xmlNode* n, const std::string& source) {
    if (!n || n->type != XML_ELEMENT_NODE) return source;
    const auto up = base_of(n->parent, source);
    const auto own = attribute(const_cast<xmlNode*>(n), "base", "", "http://www.w3.org/XML/1998/namespace");
    return own.empty() ? up : url_join(up, own);
}

Read read_xml(std::string source, const std::string& url, const Value& policy) {
    if (starts_with(source, "\xEF\xBB\xBF")) source.erase(0, 3);
    must(utf8_sanitize(source) == source, "the feed is not UTF-8");
    std::string upper = source;
    for (auto& c : upper) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    must(source.find('\0') == std::string::npos && upper.find("<!DOCTYPE") == std::string::npos && upper.find("<!ENTITY") == std::string::npos, "the feed's XML declares a document type or an entity");
    if (const auto declared = Regex(R"re(\A<\?xml\s+[^?]*encoding\s*=\s*["']([^"']+)["'])re").search(source)) {
        const auto name = ascii_lower(declared->group(1));
        must(name == "utf-8" || name == "utf8", "the feed says that it is not UTF-8");
    }
    const std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        xmlReadMemory(source.data(), static_cast<int>(source.size()), nullptr, "UTF-8", XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeDoc);
    auto* root = doc ? xmlDocGetRootElement(doc.get()) : nullptr;
    must(root, "the feed's XML is broken");
    long long nodes = 0;
    const std::function<void(const xmlNode*, long long)> count = [&](const xmlNode* n, long long depth) {
        if (n->type != XML_ELEMENT_NODE) return;
        must(++nodes <= policy.integer("max_xml_nodes") && depth <= policy.integer("max_xml_depth"), "the feed is over source_feeds.max_xml_nodes or max_xml_depth");
        for (const auto* c = n->children; c; c = c->next) count(c, depth + 1);
    };
    count(root, 1);
    const bool attachments = policy.find("include_attachments")->as_bool();
    Entries out{policy, {}};
    Read read;
    if (named(root, "rss") && attribute(root, "version") == "2.0") {
        auto* channel = child(root, "channel");
        must(channel, "the RSS feed has no channel");
        read = {"rss", plain(text(channel, "title")), text(channel, "language"), {}};
        for (auto* item : children(channel, "item")) {
            auto* guid = child(item, "guid");
            auto link = text(item, "link");
            if (link.empty() && guid && attribute(guid, "isPermaLink", "true") == "true") link = py_strip(own_text(guid));
            const auto title = plain(text(item, "title"));
            out.add(base_of(item, url), link, title, plain(text(item, "description")), text(item, "pubDate"), text(item, "guid"));
            if (attachments) for (auto* file : children(item, "enclosure")) out.add(base_of(file, url), attribute(file, "url"), title);
        }
    } else if (named(root, "feed", kAtom)) {
        read = {"atom", atom_text(root, "title"), attribute(root, "lang", "", "http://www.w3.org/XML/1998/namespace"), {}};
        for (auto* entry : children(root, "entry", kAtom)) {
            const auto links = children(entry, "link", kAtom);
            const auto page = std::find_if(links.begin(), links.end(), [](auto* one) { return attribute(one, "rel", "alternate") == "alternate"; });
            const auto title = atom_text(entry, "title");
            auto content = atom_text(entry, "summary"), date = text(entry, "published", kAtom);
            if (content.empty()) content = atom_text(entry, "content");
            if (date.empty()) date = text(entry, "updated", kAtom);
            out.add(base_of(page == links.end() ? entry : *page, url), page == links.end() ? "" : attribute(*page, "href"), title, content, date, text(entry, "id", kAtom));
            if (attachments) for (auto* one : links) if (attribute(one, "rel") == "enclosure") out.add(base_of(one, url), attribute(one, "href"), title);
        }
    } else {
        const bool index = named(root, "sitemapindex", kSitemap);
        must(index || named(root, "urlset", kSitemap), "the XML is no RSS 2.0, Atom or sitemap");
        read.format = "sitemap";
        for (auto* one : children(root, index ? "sitemap" : "url", kSitemap)) {
            const auto address = text(one, "loc", kSitemap);
            out.add(base_of(one, url), address, address, "", text(one, "lastmod", kSitemap), "", index);
        }
    }
    read.entries = std::move(out.all);
    return read;
}

// ── JSON ──

std::string said(const Value& from, const char* key, bool needed = false) {
    const auto* value = from.find(key);
    must(value ? value->is_string() : !needed, "a field of the JSON feed is not text");
    return value ? value->as_string() : "";
}

Read read_json_feed(const Value& feed, const std::string& url, const Value& policy) {
    must(feed.is_object(), "the JSON is no feed");
    const auto version = said(feed, "version", true);
    must(version == "https://jsonfeed.org/version/1" || version == "https://jsonfeed.org/version/1.1", "the JSON is no feed of jsonfeed.org");
    Read read{"json_feed", said(feed, "title", true), said(feed, "language"), {}};
    const auto* items = feed.find("items");
    must(items && items->is_array(), "the JSON feed has no items");
    Entries out{policy, {}};
    const auto first = [](std::initializer_list<std::string> all) { for (const auto& one : all) if (!one.empty()) return one; return std::string(); };
    for (const auto& item : items->as_array()) {
        must(item.is_object(), "an item of the JSON feed is no record");
        const auto id = said(item, "id", true), title = said(item, "title");
        out.add(url, first({said(item, "url"), said(item, "external_url")}), title, first({said(item, "content_text"), plain(said(item, "content_html")), said(item, "summary")}),
                first({said(item, "date_published"), said(item, "date_modified")}), id);
        const auto* files = item.find("attachments");
        must(!files || files->is_array(), "the attachments of an item are no list");
        if (files)
            for (const auto& file : files->as_array()) {
                must(file.is_object(), "an attachment is no record");
                const auto address = said(file, "url", true);
                if (policy.find("include_attachments")->as_bool()) out.add(url, address, title, "", "", id);
            }
    }
    read.entries = std::move(out.all);
    return read;
}

using Path = std::vector<std::string>;

const Value* at(const Value* value, const Path& path) {
    for (const auto& part : path) {
        if (value && value->is_object()) value = value->find(part);
        else if (value && value->is_array() && !part.empty() && part.size() < 10 && part.find_first_not_of("0123456789") == std::string::npos && std::stoul(part) < value->size()) value = &value->as_array()[std::stoul(part)];
        else return nullptr;
    }
    return value;
}

std::string api_text(const Value* value) {
    if (!value || value->is_null()) return "";
    if (value->is_string()) return value->as_string();
    if (value->is_int()) return std::to_string(value->as_int());
    must(value->is_array() && std::all_of(value->as_array().begin(), value->as_array().end(), [](const auto& one) { return one.is_string(); }), "a mapped field of the JSON is neither text nor a whole number");
    std::vector<std::string> lines;
    for (const auto& one : value->as_array()) lines.push_back(one.as_string());
    return join(lines, "\n");
}

std::string escaped(const std::string& text) {  // urllib.parse.quote(text, safe="")
    std::string out;
    for (const unsigned char c : text) {
        if (std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '~') out += static_cast<char>(c);
        else { char hex[4]; std::snprintf(hex, sizeof hex, "%%%02X", c); out += hex; }
    }
    return out;
}

void check_json(const Value& value, const Value& api, long long depth, long long& nodes) {
    must(++nodes <= api.integer("max_json_nodes") && depth <= api.integer("max_json_depth"), "the JSON is over site_api.max_json_nodes or max_json_depth");
    if (value.is_array()) for (const auto& one : value.as_array()) check_json(one, api, depth + 1, nodes);
    if (!value.is_object()) return;
    std::set<std::string> names;
    for (const auto& [name, one] : value.members()) {
        must(names.insert(name).second, "the JSON has one key twice");
        check_json(one, api, depth + 1, nodes);
    }
}

Read read_api(const Value& answer, const std::string& url, const Value& policy) {
    const auto& api = *policy.find("site_api");
    const auto origins = texts(api, "source_origins");
    must(std::any_of(origins.begin(), origins.end(), [&](const auto& one) { return url_origin(one) == url_origin(url); }), "the address is not one of site_api.source_origins");
    long long nodes = 0;
    check_json(answer, api, 0, nodes);
    Entries out{policy, {}};
    for (const auto& mapping : api.find("mappings")->as_array()) {
        const auto path = [&](const char* key) { return texts(mapping, key); };
        const auto rows = path("entries_path"), address = path("url_path");
        const auto* found = at(&answer, rows);
        if (!found || found->is_null()) continue;
        const bool list = found->is_array();
        for (size_t i = 0; i < (list ? found->size() : 1); ++i) {
            const auto& row = list ? found->as_array()[i] : *found;
            const auto field = [&](const char* key) { return record::given(mapping, key) ? api_text(at(&row, path(key))) : ""; };
            auto observed = api_text(at(&row, address));
            if (record::given(mapping, "url_template") && !observed.empty()) observed = replace_all(mapping.str("url_template"), "{value}", escaped(observed));
            auto whole = rows;
            if (list) whole.push_back(std::to_string(i));
            whole.insert(whole.end(), address.begin(), address.end());
            std::string locator;
            for (const auto& part : whole) locator += "/" + replace_all(replace_all(part, "~", "~0"), "/", "~1");
            const auto relation = mapping.str("relation");
            out.add(url, observed, field("title_path"), field("content_path"), field("date_path"), field("id_path"), relation == "pagination", relation, locator);
        }
    }
    return {"json_api", api.str("title"), api.str("language"), std::move(out.all)};
}

}  // namespace

json::Value read_source_feeds(const Value& raw) {
    const auto policy = record::read("SourceFeedConfig", raw);
    const auto need = [](bool good, const std::string& key, const std::string& why) { if (!good) strict::refuse("source_feeds." + key, why); };
    const auto formats = texts(policy, "formats"), types = texts(policy, "content_types");
    const std::set<std::string> once(formats.begin(), formats.end());
    const bool api = once.count("json_api"), json = api || once.count("json_feed"), xml = once.count("rss") || once.count("atom") || once.count("sitemap");
    need(once.size() == formats.size(), "formats", "names each format once");
    need(std::set(types.begin(), types.end()).size() == types.size(), "content_types", "names each type once");
    need(api == record::given(policy, "site_api"), "site_api", "goes with the format json_api, and json_api with it");
    need(!(api && once.count("json_feed")), "formats", "holds json_feed or json_api: an answer is read in one way");
    for (const auto& type : types) need((xml && kXml.count(type)) || (json && kJson.count(type)), "content_types", type + " is no type of the formats named");
    need(policy.integer("max_field_chars") <= policy.integer("max_text_chars"), "max_field_chars", "is at most max_text_chars");
    need(policy.integer("max_links") <= policy.integer("max_entries"), "max_links", "is at most max_entries");
    if (!api) return policy;
    const auto& site = *policy.find("site_api");
    const auto origins = texts(site, "source_origins");
    need(std::set(origins.begin(), origins.end()).size() == origins.size(), "site_api.source_origins", "names each origin once");
    for (const auto& one : origins) {
        const auto parts = url_split(one);
        need(is_authored_http_url(one) && (parts.path.empty() || parts.path == "/") && !parts.has_query && !parts.has_fragment, "site_api.source_origins", "holds origins like https://api.example.org");
    }
    for (const auto& mapping : site.find("mappings")->as_array()) {
        for (const char* key : {"entries_path", "url_path", "title_path", "content_path", "date_path", "id_path"})
            for (const auto& part : texts(mapping, key)) need(!part.empty(), std::string("site_api.mappings.") + key, "holds names, none of them empty");
        if (!record::given(mapping, "url_template")) continue;
        const auto address = mapping.str("url_template"), filled = replace_all(address, "{value}", "identifier");
        need(address.find("{value}") != std::string::npos && address.find("{value}") == address.rfind("{value}") && filled.find_first_of("{}") == std::string::npos && is_authored_http_url(filled) && !url_split(filled).has_fragment,
             "site_api.mappings.url_template", "is a web address with {value} once");
    }
    return policy;
}

bool permits_feed(const Value& policy, const std::string& kind, const std::string& mime) {
    const auto formats = texts(policy, "formats");
    if (kind == "sitemap") return kXml.contains(mime) && holds(formats, "sitemap");
    if (kJson.contains(mime)) return holds(formats, "json_feed") && !record::given(policy, "site_api");
    return kXml.contains(mime) && (holds(formats, "rss") || holds(formats, "atom"));
}

std::string feed_title(const Value& feed) {
    if (const auto title = feed.str("title"); !title.empty()) return title;
    for (const auto& entry : feed.find("entries")->as_array())
        for (const char* key : {"title", "observed_url"}) if (const auto said = entry.str(key); !said.empty()) return said;
    return "";
}

std::string feed_text(const Value& feed) {
    std::vector<std::string> lines{feed.str("title")};
    for (const auto& entry : feed.find("entries")->as_array())
        for (const char* key : {"title", "content", "observed_url", "declared_date"}) lines.push_back(entry.str(key));
    std::erase(lines, "");
    return join(lines, "\n\n");
}

std::vector<std::pair<std::string, std::string>> feed_links(const Value& feed) {
    std::vector<std::pair<std::string, std::string>> out;
    std::set<std::string> seen;
    for (const auto& entry : feed.find("entries")->as_array()) {
        const auto written = entry.str("observed_url"), url = written.empty() ? "" : reference_url(entry.str("base_url"), written);
        if (url.empty() || static_cast<long long>(out.size()) >= feed.find("policy")->integer("max_links") || !seen.insert(url).second) continue;
        out.emplace_back(url, entry.str("title").empty() ? written : entry.str("title"));
    }
    return out;
}

json::Value read_feed(const std::string& raw, const std::string& url, const std::string& content_type, const Value& policy) {
    must(!raw.empty() && static_cast<long long>(raw.size()) <= policy.integer("max_input_bytes") && holds(texts(policy, "content_types"), content_type), "the feed is empty, over source_feeds.max_input_bytes or of a type not named");
    Read read;
    if (kXml.count(content_type)) read = read_xml(raw, url, policy);
    else {
        Value answer;
        try { answer = json::parse(raw); } catch (const std::exception& e) { throw std::invalid_argument(std::string("the feed is not JSON: ") + e.what()); }
        read = record::given(policy, "site_api") ? read_api(answer, url, policy) : read_json_feed(answer, url, policy);
    }
    must(holds(texts(policy, "formats"), read.format), "the feed is of a format that source_feeds.formats leaves out");
    const auto most = policy.integer("max_field_chars");
    bool fits = static_cast<long long>(py_len(read.title)) <= most && static_cast<long long>(py_len(read.language)) <= most;
    for (const auto& entry : read.entries)
        for (const auto& [_, value] : entry.members()) fits &= !value.is_string() || static_cast<long long>(py_len(value.as_string())) <= most;
    must(fits, "a field of the feed is over source_feeds.max_field_chars");
    auto feed = record::read("SourceFeedEvidence", fields({{"schema", "ghimera.source-feed-evidence/1"}, {"policy", policy}, {"source_url", url}, {"source_sha256", sha256_hex(raw)}, {"content_type", content_type},
                                                           {"format", read.format}, {"title", read.title}, {"declared_language", read.language}, {"entries", read.entries}}));
    const auto text = feed_text(feed);
    must(!py_strip(text).empty() && !py_strip(feed_title(feed)).empty(), "the feed says nothing");
    must(static_cast<long long>(py_len(text)) <= policy.integer("max_text_chars"), "the feed's text is over source_feeds.max_text_chars");
    must(static_cast<long long>(record::text(feed).size()) <= policy.integer("max_output_bytes"), "what the feed gives is over source_feeds.max_output_bytes");
    return feed;
}

}  // namespace ghn::ai
