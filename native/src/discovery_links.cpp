#include "discovery_links.hpp"

#include <algorithm>
#include <map>
#include <set>

#include "html.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {
// Commas in URI references and quoted parameter values do not end a link.
std::vector<std::string> parts(const std::string& text, char delimiter) {
    std::vector<std::string> out;
    size_t start = 0;
    char close = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const auto c = text[i];
        if (close) {
            if (c == close)
                close = 0;
            else if (close == '"' && c == '\\')
                ++i;
        } else if (c == '<')
            close = '>';
        else if (c == '"')
            close = '"';
        else if (c == delimiter) {
            out.push_back(py_strip(text.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (!close) out.push_back(py_strip(text.substr(start)));
    return out;
}

std::string relation(const std::string& rel, const std::string& type, bool language) {
    const auto mime = ascii_lower(py_strip(type.substr(0, type.find(';'))));
    for (const auto& token : py_split(ascii_lower(rel))) {
        if (token == "sitemap" || token == "next" || token == "section" || token == "item" || token == "archives" ||
            token == "canonical")
            return token;
        if (token != "alternate") continue;
        if (mime == "application/rss+xml" || mime == "application/atom+xml" || mime == "application/feed+json")
            return "feed";
        if (language && (mime.empty() || mime == "text/html" || mime == "application/xhtml+xml")) return "language";
    }
    return {};
}
}  // namespace

std::vector<PublishedLink> published_links(const HtmlDoc* html, const std::string& base, const std::string& header) {
    std::vector<PublishedLink> result;
    const auto add = [&](const std::string& origin, const std::string& href, const std::string& kind,
                         const std::string& lang) {
        if (kind.empty() || href.empty() || href.size() > 8192 || href.find_first_of("<>\"\\\r\n") != std::string::npos)
            return;
        if ((kind == "feed" || kind == "sitemap") && href.find('#') != std::string::npos) return;
        if (kind == "language" &&
            (lang.size() > 64 ||
             lang.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") !=
                 std::string::npos))
            return;
        auto url = url_defrag(url_join(origin, href));
        if (url.size() <= 8192 && is_authored_http_url(url))
            result.push_back({std::move(url), kind, kind == "language" ? lang : ""});
    };
    if (header.size() <= 65536)
        for (const auto& entry : parts(header, ',')) {
            auto fields = parts(entry, ';');
            if (fields.empty() || !fields.front().starts_with('<') || !fields.front().ends_with('>')) continue;
            std::map<std::string, std::string> params;
            for (size_t i = 1; i < fields.size(); ++i) {
                const auto equals = fields[i].find('=');
                if (equals == std::string::npos) continue;
                auto value = py_strip(fields[i].substr(equals + 1));
                if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                    value = value.substr(1, value.size() - 2);
                params.emplace(ascii_lower(py_strip(fields[i].substr(0, equals))), value);
            }
            if (params.contains("anchor")) continue;
            add(base, fields.front().substr(1, fields.front().size() - 2),
                relation(params["rel"], params["type"], !params["hreflang"].empty()), params["hreflang"]);
        }
    if (html) {
        const auto origin = html_base_url(*html, base);
        for (auto* node : html->iter({"link", "a"})) {
            const auto rel = attr(node, "rel");
            if (rel.empty()) continue;
            add(origin, py_strip(attr(node, "href")),
                relation(rel, attr(node, "type"), !attr(node, "hreflang").empty()), attr(node, "hreflang"));
        }
    }
    return result;
}

bool navigation_query(const std::string& url) {
    const auto address = url_split(url);
    if (!address.has_query) return true;
    if (address.query.empty() || address.query.size() > 512 ||
        address.query.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._~-=&") !=
            std::string::npos)
        return false;
    std::set<std::string> names;
    for (const auto& field : parts(address.query, '&')) {
        const auto eq = field.find('=');
        if (eq == std::string::npos || eq + 1 == field.size()) return false;
        const auto name = field.substr(0, eq), value = field.substr(eq + 1);
        if (!names.insert(name).second) return false;
        if (name == "cursor" || name == "after" || name == "before") {
            if (value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._~-") !=
                std::string::npos)
                return false;
        } else if ((name != "page" && name != "offset" && name != "p" && name != "start") || value.size() > 10 ||
                   value.find_first_not_of("0123456789") != std::string::npos)
            return false;
    }
    return !names.empty();
}

bool archive_path(const std::string& url) {
    const auto addr = url_split(url);
    const auto path = ascii_lower(addr.path);
    for (const auto* prefix : {"/archive", "/archives", "/section", "/sections", "/page", "/category", "/calendar"})
        if (path == prefix || path.starts_with(std::string(prefix) + "/")) return true;
    return addr.has_query && navigation_query(url);
}

std::string retained_links(const std::string& header, const std::string& base) {
    std::string result;
    for (const auto& link : published_links(nullptr, base, header)) {
        if (!navigation_query(link.url) || public_http_origin(link.url) != public_http_origin(base) ||
            link.url.find_first_of(" \t") != std::string::npos || link.relation == "feed" || link.relation == "sitemap")
            continue;
        auto entry = "<" + link.url +
                     ">; rel=" + (link.relation == "language" ? "alternate; hreflang=" + link.language : link.relation);
        if (result.size() + entry.size() + 2 > 65536) break;
        if (!result.empty()) result += ", ";
        result += entry;
    }
    return result;
}
}  // namespace ghn
