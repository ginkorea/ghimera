// Feeds and JSON lists as pages of a run ([source_feeds], ghimera.source-feeds/1): RSS, Atom, sitemaps, JSON
// Feed, and a site's own JSON by a mapping of its fields. What a feed says of its entries is kept as said, with
// its links as leads; no address in it is contacted here (port of ghimera.source_feed_parse and source_api).
#pragma once
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"

namespace ghn::ai {

json::Value read_source_feeds(const json::Value& raw);  // SourceFeedConfig; throws SpecError

bool permits_feed(const json::Value& policy, const std::string& kind, const std::string& mime);

// A SourceFeedEvidence record. Throws std::invalid_argument when the bytes are no feed the settings take.
json::Value read_feed(const std::string& raw, const std::string& url, const std::string& content_type, const json::Value& policy);

std::string feed_title(const json::Value& feed);
std::string feed_text(const json::Value& feed);
std::vector<std::pair<std::string, std::string>> feed_links(const json::Value& feed);  // address and words

}  // namespace ghn::ai
