#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace ghn {

struct Sitemap {
    std::vector<std::string> children;
    std::vector<std::pair<std::string, std::string>> articles;  // URL and explicit publication date
};

std::string publisher_discovery_body(const std::string& body, size_t limit);
Sitemap read_sitemap(const std::string& body, const std::string& url, size_t limit, size_t entry_limit);

}  // namespace ghn
