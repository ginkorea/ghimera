#pragma once

#include <string>
#include <vector>

namespace ghn {
class HtmlDoc;

struct PublishedLink {
    std::string url;
    std::string relation;
};

std::vector<PublishedLink> published_links(const HtmlDoc* html, const std::string& base,
                                           const std::string& header);
bool navigation_query(const std::string& url);
bool archive_path(const std::string& url);
std::string retained_links(const std::string& header, const std::string& base);
}  // namespace ghn
