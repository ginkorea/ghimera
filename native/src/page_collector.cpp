#include "page_collector.hpp"

#include <algorithm>
#include <stdexcept>

#include "url.hpp"
#include "util.hpp"

namespace ghn {

PageNavigation::PageNavigation(const Site& site) : site_(site) {
    for (const auto& pattern : site.stop) stop_.emplace_back(pattern);
    for (const auto& pattern : site.follow) follow_.emplace_back(pattern);
    for (const auto& pattern : site.explore) explore_.emplace_back(pattern);
    for (const auto& pattern : site.paginate) paginate_.emplace_back(pattern);
    for (const auto& term : site.terms) terms_.push_back(ascii_lower(term));
}

PageNavigation::Target PageNavigation::classify(const Seed& seed, const std::string& base,
                                                const std::string& link, const std::string& text,
                                                bool publisher, bool durable) const {
    auto url = publisher ? publisher_url(url_join(base, link)) : link;
    if (url.empty()) return {};
    if (durable) {
        const auto address = url_split(url);
        if ((address.scheme != "http" && address.scheme != "https") ||
            address.netloc.find('@') != std::string::npos) return {};
    }
    const auto matches = [&](const std::vector<Regex>& rules) {
        return std::any_of(rules.begin(), rules.end(), [&](const auto& rule) {
            return rule.search(url).has_value();
        });
    };
    if (matches(stop_) || !site_.allows(url_host(url))) return {};
    const bool section = matches(explore_);
    // API answers can lead to more rows. Only their other links default to articles.
    bool article = follow_.empty() ? (seed.kind == "json" ? !section : publisher && seed.kind == "feed")
                                   : matches(follow_);
    if (article && !terms_.empty()) {
        const auto haystack = ascii_lower(text + " " + url);
        article = std::any_of(terms_.begin(), terms_.end(), [&](const auto& term) {
            return haystack.find(term) != std::string::npos;
        });
    }
    const bool next = !article && matches(paginate_);
    return {std::move(url), section, article, next};
}


FeedRead PageCollector::discover(const Seed& seed, const Response& response, const std::string& rendered) const {
    if (!seed.lists_entries()) {
        auto links = rendered.empty()
            ? parser_.list(spec_, site_, response.body, response.header("content-type"), response.final_url)
            : parser_.list(spec_, site_, rendered, "text/html; charset=utf-8", response.final_url);
        return {std::move(links), std::nullopt};
    }
    auto read = parser_.feed(spec_, site_, seed, response.body, response.final_url);
    if ((seed.attachments || seed.keep_document) && !read.listing)
        throw std::runtime_error("feed settings require a structured listing");
    if (seed.attachments)
        for (const auto& entry : read.listing->entries)
            if (entry.attachment && !entry.url.empty()) read.links.emplace_back(entry.url, entry.title, "");
    return read;
}

Extracted PageCollector::article(const Response& response, const std::string* rendered,
                                 const std::string& link_text, const std::string& date_hint,
                                 bool drifted, const FieldMemory* fields) const {
    // Even an empty rendered page must not silently fall back to the original.
    return parser_.item(spec_, site_, {rendered ? *rendered : response.body,
                         rendered ? "text/html; charset=utf-8" : response.header("content-type"),
                         response.final_url, link_text, date_hint, drifted}, fields);
}

}  // namespace ghn
