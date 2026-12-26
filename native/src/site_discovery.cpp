#include "site_discovery.hpp"

#include <algorithm>
#include <set>

#include "html.hpp"
#include "profiles.hpp"
#include "record_json.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

PublishedSources discover_sources(const std::string& url, const Response& response, const Response* robots_file,
                                  const RobotsRules& robots) {
    const auto type = response.content_type();
    if (response.final_url != url || response.status != 200 || response.truncated || response.body.empty() ||
        (type != "text/html" && type != "application/xhtml+xml"))
        throw SpecError("discovery needs a complete HTML response at the supplied URL without redirects");
    const auto text = decode_body(response.body, response.header("content-type"));
    if (const auto reason = html_barrier(type, text); !reason.empty()) throw SpecError("discovery refused: " + reason);

    if (public_http_origin(url).empty() || !is_authored_http_url(url) || !robots.allowed(url) ||
        url.find_first_of("?#") != std::string::npos)
        throw SpecError("discovery requires an allowed landing page on a standard port");
    return published_sources(HtmlDoc(text), url, robots, robots_file);
}

PublishedSources published_sources(const HtmlDoc& doc, const std::string& url, const RobotsRules& robots,
                                   const Response* robots_file) {
    const auto origin = public_http_origin(url);
    const auto eligible = [&](const std::string& target) {
        return !origin.empty() && is_authored_http_url(target) && public_http_origin(target) == origin &&
               robots.allowed(target);
    };
    if (origin.empty()) return {};
    const auto base = html_base_url(doc, url);
    std::set<std::string> seen{canonical_url(url)};
    std::vector<std::string> feeds, maps;
    const auto add = [&](const std::string& target, bool sitemap) {
        auto& destinations = sitemap ? maps : feeds;
        // Never copy an opaque query or fragment into a reusable configuration.
        if (destinations.size() >= 8 || target.find_first_of("?#") != std::string::npos || !eligible(target)) return;
        const auto seed = canonical_url(target);
        if (seen.insert(seed).second) destinations.push_back(seed);
    };

    // Read explicit publisher declarations only. A normal hyperlink is never taken as a feed.
    for (auto* node : doc.iter({"link"})) {
        const auto href = py_strip(attr(node, "href"));
        if (href.empty() || href.size() > 8192) continue;
        const auto rel = py_split(ascii_lower(attr(node, "rel")));
        const auto has = [&](const char* token) { return std::find(rel.begin(), rel.end(), token) != rel.end(); };
        const auto type_attr = attr(node, "type");
        const auto mime = ascii_lower(py_strip(type_attr.substr(0, type_attr.find(';'))));
        if (has("sitemap"))
            add(url_join(base, href), true);
        else if (has("alternate") &&
                 (mime == "application/rss+xml" || mime == "application/atom+xml" || mime == "application/feed+json"))
            add(url_join(base, href), false);
    }
    const auto robots_url = origin + "/robots.txt";
    if (robots_file) {
        const auto& file = *robots_file;
        if (file.status == 200 && !file.truncated && file.final_url == robots_url && file.content_type() != "text/html")
            for (const auto& line : py_splitlines(utf8_sanitize(file.body))) {
                const auto colon = line.find(':');
                if (colon == std::string::npos || ascii_lower(py_strip(line.substr(0, colon))) != "sitemap") continue;
                const auto value = line.substr(colon + 1);
                add(py_strip(value.substr(0, value.find('#'))), true);
            }
    }

    bool article = false;
    for (auto* node : doc.iter({"meta"}))
        if (ascii_lower(attr(node, "property")) == "og:type" && ascii_lower(attr(node, "content")) == "article")
            article = true;
    bool listing = false;
    if (!article)
        for (auto* node : doc.iter({"a"})) {
            const auto href = py_strip(attr(node, "href"));
            if (href.empty() || href.size() > 8192 || href.front() == '#') continue;
            const auto target = url_defrag(url_join(base, href));
            if (eligible(target) && !seen.contains(canonical_url(target))) {
                listing = true;
                break;
            }
        }

    return {origin, listing, std::move(feeds), std::move(maps)};
}

namespace profiles {

Value discovery_draft(Value draft, const std::string& id, const PublishedSources& sources) {
    const auto& [origin, listing, feeds, maps] = sources;
    auto& site = *draft.find("sites")->find(id);
    auto& seeds = site.find("seeds")->as_array();
    if (listing) seeds.front().set("kind", "list");
    for (const auto& url : feeds)
        seeds.push_back(ai::fields({{"url", url}, {"kind", "feed"}}));
    for (const auto& url : maps)
        seeds.push_back(ai::fields({{"url", url}, {"kind", "sitemap"}}));
    if (listing || seeds.size() > 1) {
        // Escape the literal origin in a pattern compatible with both regex engines.
        std::string follow = "^";
        for (char c : origin) {
            if (std::string_view(R"(.^$|()[]{}*+?\)").find(c) != std::string_view::npos) follow += '\\';
            follow += c;
        }
        site.set("follow", json::Array{follow + "/"});
        // The sitemap reader can spend half of this allowance. Leave room for every feed.
        const int heads = 1 + static_cast<int>(feeds.size());
        site.set("max_pages_per_run",
                 std::max(3, maps.empty() ? heads : 2 * std::max(heads, static_cast<int>(maps.size()))));
    }
    draft.find("profiles")->find("monitor")->set("enabled", false);
    compile(draft);
    return draft;
}

}  // namespace profiles
}  // namespace ghn
