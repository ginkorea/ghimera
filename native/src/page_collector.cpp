#include "page_collector.hpp"

#include <algorithm>
#include <stdexcept>

#include "compat/messages.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

// Preserve existing validator ownership across upgrades, including shared URL caches.
std::string PageCollector::cache_prefix(bool durable, const std::string& page_namespace) const {
    if (durable) return "watch discovery " + spec_.watch_id + " " + site_.site_id + " ";
    if (site_.keeps_discovery_url() || site_.public_archive()) {
        const auto* prefix = site_.keeps_discovery_url() ? "publisher:" : compat::messages::page_keys;
        return prefix + spec_.watch_id + ":" + site_.site_id + " discovery ";
    }
    if (!site_.document_config_sha256.empty()) return "document:" + spec_.watch_id + ":" + site_.site_id + " ";
    return page_namespace.empty() ? "" : page_namespace + " ";
}

PageNavigation::PageNavigation(const Site& site) : site_(site) {
    for (const auto& pattern : site.stop)
        stop_.emplace_back(pattern);
    for (const auto& pattern : site.follow)
        follow_.emplace_back(pattern);
    for (const auto& pattern : site.explore)
        explore_.emplace_back(pattern);
    for (const auto& pattern : site.paginate)
        paginate_.emplace_back(pattern);
    for (const auto& term : site.terms)
        terms_.push_back(ascii_lower(term));
}

namespace {
bool matches(const std::vector<Regex>& rules, const std::string& url) {
    return std::ranges::any_of(rules, [&](const Regex& rule) { return rule.search(url).has_value(); });
}
}  // namespace

bool PageNavigation::stopped(const std::string& url) const {
    return matches(stop_, url);
}

bool PageNavigation::selected(const std::string& url) const {
    return follow_.empty() || matches(follow_, url) || matches(paginate_, url);
}

PageNavigation::Target PageNavigation::classify(const Seed& seed, const std::string& base, const std::string& link,
                                                const std::string& text, bool publisher, bool durable) const {
    auto url = publisher ? publisher_url(url_join(base, link)) : link;
    if (url.empty()) return {};
    if (durable) {
        const auto address = url_split(url);
        if ((address.scheme != "http" && address.scheme != "https") || address.netloc.find('@') != std::string::npos)
            return {};
    }
    if (stopped(url) || !site_.allows(url_host(url))) return {};
    const bool section = matches(explore_, url);
    // API answers can lead to more rows. Only their other links default to articles.
    bool article =
        follow_.empty() ? (seed.kind == "json" ? !section : publisher && seed.kind == "feed") : matches(follow_, url);
    if (article && !terms_.empty()) {
        const auto haystack = ascii_lower(text + " " + url);
        article = std::any_of(terms_.begin(), terms_.end(),
                              [&](const auto& term) { return haystack.find(term) != std::string::npos; });
    }
    const bool next = !article && matches(paginate_, url);
    return {std::move(url), section, article, next};
}

FeedRead PageCollector::discover(const Seed& seed, const Response& response, const std::string& rendered) const {
    if (!seed.lists_entries()) {
        return rendered.empty()
                   ? parser_.listing(spec_, site_, response.body, response.header("content-type"), response.final_url)
                   : parser_.listing(spec_, site_, rendered, "text/html; charset=utf-8", response.final_url);
    }
    auto read = parser_.feed(spec_, site_, seed, response.body, response.final_url);
    if ((seed.attachments || seed.keep_document) && !read.listing)
        throw std::runtime_error("feed settings require a structured listing");
    if (seed.attachments)
        for (const auto& entry : read.listing->entries)
            if (entry.attachment && !entry.url.empty()) read.links.emplace_back(entry.url, entry.title, "");
    return read;
}

Extracted PageCollector::article(const Response& response, const std::string* rendered, const std::string& link_text,
                                 const std::string& date_hint, bool drifted, const FieldMemory* fields) const {
    // Even an empty rendered page must not silently fall back to the original.
    return parser_.item(spec_, site_,
                        {rendered ? *rendered : response.body,
                         rendered ? "text/html; charset=utf-8" : response.header("content-type"), response.final_url,
                         link_text, date_hint, drifted},
                        fields);
}

}  // namespace ghn
