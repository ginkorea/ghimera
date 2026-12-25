#include "listing.hpp"

#include <curl/curl.h>
#include <libxml/parser.h>
#include <libxml/tree.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <set>
#include <stdexcept>

#include "html.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

namespace {

constexpr size_t kMaxEntries = 10000;
constexpr size_t kEvidenceEntries = 1000;

void add(Listing& list, ListedEntry entry, const std::string& base) {
    if (list.entries.size() == kMaxEntries) throw std::invalid_argument("the list holds more than 10,000 entries");
    if (!entry.observed.empty()) {
        auto url = url_defrag(url_join(base, entry.observed));
        if (is_authored_http_url(url)) entry.url = std::move(url);
    }
    list.entries.push_back(std::move(entry));
}

std::string plain(const std::string& html) {
    if (html.find_first_of("<&") == std::string::npos) return collapse(html);
    HtmlDoc doc("<html><body>" + html + "</body></html>");
    for (auto* node : doc.iter({"script", "style"})) xmlNodeSetContent(node, BAD_CAST "");
    return doc.root() ? collapse(text_content(doc.root())) : "";
}

bool named(const xmlNode* node, const char* name) {
    return node->type == XML_ELEMENT_NODE && ascii_lower(reinterpret_cast<const char*>(node->name)) == name;
}

xmlNode* child(xmlNode* parent, const char* name) {
    for (auto* node = parent->children; node; node = node->next) if (named(node, name)) return node;
    return nullptr;
}

std::string content_of(xmlNode* node) {
    if (!node) return "";
    const std::unique_ptr<xmlChar, decltype(xmlFree)> text(xmlNodeGetContent(node), xmlFree);
    return text ? py_strip(reinterpret_cast<const char*>(text.get())) : "";
}

std::string words_of(xmlNode* node) { return node && attr(node, "type") != "text" ? plain(content_of(node)) : content_of(node); }

std::string first_of(xmlNode* parent, std::initializer_list<const char*> names) {
    for (const char* name : names) if (auto text = content_of(child(parent, name)); !text.empty()) return text;
    return "";
}

Listing read_xml_feed(const std::string& body, const std::string& url, bool attachments) {
    const auto head = ascii_lower(body.substr(0, 4096));
    if (head.find("<!doctype") != std::string::npos || head.find("<!entity") != std::string::npos)
        throw std::invalid_argument("feed declares a DTD or entity; refused");
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        xmlReadMemory(body.data(), static_cast<int>(body.size()), url.c_str(), nullptr,
                      XML_PARSE_NONET | XML_PARSE_NOCDATA | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeDoc);
    auto* root = doc ? xmlDocGetRootElement(doc.get()) : nullptr;
    if (!root || doc->intSubset || doc->extSubset) throw std::invalid_argument("feed is not well-formed XML");
    const auto base_of = [&](xmlNode* node) {
        const std::unique_ptr<xmlChar, decltype(xmlFree)> base(xmlNodeGetBase(doc.get(), node), xmlFree);
        return base ? std::string(reinterpret_cast<const char*>(base.get())) : url;
    };
    Listing list;
    if (named(root, "feed")) {
        list.format = "atom";
        list.title = words_of(child(root, "title"));
        list.language = attr(root, "lang");
        for (auto* node = root->children; node; node = node->next) {
            if (!named(node, "entry")) continue;
            auto title = words_of(child(node, "title"));
            auto content = words_of(child(node, "summary"));
            if (content.empty()) content = words_of(child(node, "content"));
            xmlNode* page = nullptr;
            for (auto* link = node->children; link; link = link->next)
                if (!page && named(link, "link") && (attr(link, "rel").empty() || attr(link, "rel") == "alternate")) page = link;
            add(list, {"", page ? py_strip(attr(page, "href")) : "", title, std::move(content), first_of(node, {"published", "updated"}),
                       first_of(node, {"id"}), "", "", false}, base_of(page ? page : node));
            if (attachments)
                for (auto* link = node->children; link; link = link->next)
                    if (named(link, "link") && attr(link, "rel") == "enclosure")
                        add(list, {"", py_strip(attr(link, "href")), title, "", "", "", "", "", true}, base_of(link));
        }
        return list;
    }
    auto* channel = child(root, "channel");
    if ((!named(root, "rss") && !named(root, "rdf")) || !channel) throw std::invalid_argument("expected an RSS or Atom feed");
    list.format = "rss";
    list.title = plain(first_of(channel, {"title"}));
    list.language = first_of(channel, {"language"});
    for (auto* node = (named(root, "rss") ? channel : root)->children; node; node = node->next) {
        if (!named(node, "item")) continue;
        auto* guid = child(node, "guid");
        auto observed = first_of(node, {"link"});
        if (observed.empty() && guid && ascii_lower(attr(guid, "ispermalink")) != "false" && attr(guid, "isPermaLink") != "false")
            observed = content_of(guid);
        const auto title = plain(first_of(node, {"title"}));
        add(list, {"", std::move(observed), title, plain(first_of(node, {"description", "encoded"})),
                   first_of(node, {"pubdate", "date", "published"}), content_of(guid), "", "", false}, base_of(node));
        if (attachments)
            for (auto* file = node->children; file; file = file->next)
                if (named(file, "enclosure")) add(list, {"", py_strip(attr(file, "url")), title, "", "", "", "", "", true}, base_of(file));
    }
    return list;
}

std::string escaped(const std::string& text) {
    const std::unique_ptr<char, decltype(&curl_free)> out(curl_easy_escape(nullptr, text.c_str(), static_cast<int>(text.size())), curl_free);
    return out ? out.get() : "";
}

std::string string_at(const json::Value& row, const char* name) {
    const auto* value = row.find(name);
    return value && value->is_string() ? py_strip(value->as_string()) : "";
}

Listing read_json_feed(const std::string& body, const std::string& url, bool attachments) {
    const auto feed = json::parse(body.substr(body.find('{')));
    const auto* items = feed.find("items");
    if (feed.str("version").find("jsonfeed.org/version/") == std::string::npos || !items || !items->is_array())
        throw std::invalid_argument("expected a JSON Feed; other JSON uses a json or api seed");
    Listing list{"json_feed", string_at(feed, "title"), string_at(feed, "language"), {}};
    for (const auto& item : items->as_array()) {
        if (!item.is_object()) continue;
        const auto id = string_at(item, "id"), title = string_at(item, "title");
        auto observed = string_at(item, "url");
        if (observed.empty()) observed = string_at(item, "external_url");
        if (observed.empty() && is_http_url(id)) observed = id;
        auto content = string_at(item, "content_text");
        if (content.empty()) content = plain(string_at(item, "content_html"));
        if (content.empty()) content = string_at(item, "summary");
        auto date = string_at(item, "date_published");
        if (date.empty()) date = string_at(item, "date_modified");
        add(list, {"", std::move(observed), title, std::move(content), std::move(date), id, "", "", false}, url);
        if (const auto* files = attachments ? item.find("attachments") : nullptr; files && files->is_array())
            for (const auto& file : files->as_array())
                if (file.is_object()) add(list, {"", string_at(file, "url"), title, "", "", id, "", "", true}, url);
    }
    return list;
}

const json::Value* value_at(const json::Value& value, const std::vector<std::string>& path) {
    const auto* at = &value;
    for (const auto& part : path) {
        if (at->is_array()) {
            const bool number = !part.empty() && part.size() < 8 && part.find_first_not_of("0123456789") == std::string::npos;
            const auto index = number ? static_cast<size_t>(std::stoul(part)) : SIZE_MAX;
            if (index >= at->as_array().size()) return nullptr;
            at = &at->as_array()[index];
        } else if (at = at->find(part); !at) return nullptr;
    }
    return at;
}

std::string words_at(const json::Value& row, const std::vector<std::string>& path) {
    const auto* value = value_at(row, path);
    if (!value || value->is_null()) return "";
    if (value->is_string()) return py_strip(value->as_string());
    if (value->is_int()) return std::to_string(value->as_int());
    if (value->is_array() && std::all_of(value->as_array().begin(), value->as_array().end(), [](const auto& v) { return v.is_string(); })) {
        std::string out;
        for (const auto& part : value->as_array()) out += (out.empty() ? "" : "\n") + part.as_string();
        return out;
    }
    throw std::invalid_argument("an API field is text, a whole number or a list of texts: " + join(path, "."));
}

std::string pointer(const std::vector<std::string>& path) {
    std::string out;
    for (const auto& part : path) out += "/" + replace_all(replace_all(part, "~", "~0"), "/", "~1");
    return out;
}

void refuse_repeated_names(const json::Value& value) {
    if (value.is_array()) for (const auto& child : value.as_array()) refuse_repeated_names(child);
    if (!value.is_object()) return;
    std::set<std::string_view> names;
    for (const auto& [name, child] : value.members()) {
        if (!names.insert(name).second) throw std::invalid_argument("the API's JSON says " + name + " twice in one place");
        refuse_repeated_names(child);
    }
}

}  // namespace

std::string Listing::reading_title() const {
    if (!title.empty()) return title;
    for (const auto& entry : entries) {
        if (!entry.title.empty()) return entry.title;
        if (!entry.observed.empty()) return entry.observed;
    }
    return "";
}

std::string Listing::text() const {
    std::string out = title;
    for (const auto& entry : entries)
        for (const auto* part : {&entry.title, &entry.content, &entry.observed, &entry.date})
            if (!part->empty()) out += (out.empty() ? "" : "\n\n") + *part;
    return out;
}

std::vector<std::string> Listing::links() const {
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& entry : entries) if (!entry.url.empty() && seen.insert(entry.url).second) out.push_back(entry.url);
    return out;
}

json::Value Listing::evidence() const {
    auto out = json::Value::object();
    out.set("format", format);
    out.set("entry_count", static_cast<long long>(entries.size()));
    auto rows = json::Value::array();
    for (const auto& entry : entries) {
        if (rows.as_array().size() == kEvidenceEntries) break;
        auto row = json::Value::object();
        const std::pair<const char*, const std::string*> fields[] = {
            {"url", entry.url.empty() ? &entry.observed : &entry.url}, {"title", &entry.title}, {"date", &entry.date},
            {"id", &entry.id}, {"relation", &entry.relation}, {"locator", &entry.locator}};
        for (const auto& [name, value] : fields) if (!value->empty()) row.set(name, *value);
        if (entry.attachment) row.set("attachment", true);
        rows.push(std::move(row));
    }
    out.set("entries", std::move(rows));
    return out;
}

Listing read_feed(const std::string& body, const std::string& url, bool attachments) {
    auto list = is_json_feed(body) ? read_json_feed(body, url, attachments) : read_xml_feed(body, url, attachments);
    if (py_strip(list.text()).empty()) throw std::invalid_argument("the feed says nothing");
    return list;
}

Listing read_api_listing(const std::string& body, const std::string& url, const std::vector<ApiLinks>& links) {
    const auto document = json::parse(body);
    refuse_repeated_names(document);
    Listing list;
    list.format = "json_api";
    bool found = false;
    for (const auto& mapping : links) {
        const auto* rows = value_at(document, mapping.rows);
        if (!rows || rows->is_null()) continue;
        found = true;
        const auto read = [&](const json::Value& row, std::vector<std::string> at) {
            auto observed = words_at(row, mapping.url);
            if (!mapping.address.empty() && !observed.empty())
                observed = replace_all(mapping.address, "{value}", escaped(observed));
            at.insert(at.end(), mapping.url.begin(), mapping.url.end());
            const auto field = [&](const std::vector<std::string>& path) { return path.empty() ? std::string() : words_at(row, path); };
            add(list, {"", std::move(observed), field(mapping.title), field(mapping.content), field(mapping.date),
                       field(mapping.id), mapping.relation, pointer(at), false}, url);
        };
        if (!rows->is_array()) { read(*rows, mapping.rows); continue; }
        size_t index = 0;
        for (const auto& row : rows->as_array()) {
            auto at = mapping.rows;
            at.push_back(std::to_string(index++));
            read(row, std::move(at));
        }
    }
    if (!found) throw std::invalid_argument("none of the seed's links has its rows in this answer");
    return list;
}

}  // namespace ghn
