// A feed or a JSON API's answer read as a list: which addresses it names, what it says about each,
// and, for an API of papers or reports, which of them it cites and which cite it. It can also be
// kept as a document of its own, so a summary is not lost when the page behind it can't be read.
#pragma once
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"

namespace ghn {

struct ListedEntry {
    std::string url;       // absolute, empty when the entry names no usable address
    std::string observed;  // as written
    std::string title, content, date, id;
    std::string relation;  // API: result, references, cited_by, pagination
    std::string locator;   // API: a JSON pointer to the address
    bool attachment = false;
};

struct Listing {
    std::string format, title, language;  // rss, atom, json_feed, json_api
    std::vector<ListedEntry> entries;

    std::string reading_title() const;
    std::string text() const;
    std::vector<std::string> links() const;
    json::Value evidence() const;
};

// Throws std::invalid_argument when the document is not what it should be, or holds over 10,000 entries.
Listing read_feed(const std::string& body, const std::string& url, bool attachments);
Listing read_api_listing(const std::string& body, const std::string& url, const std::vector<ApiLinks>& links);

}  // namespace ghn
