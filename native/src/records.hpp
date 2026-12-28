#pragma once

#include "dates.hpp"
#include "spec.hpp"

namespace ghn {

struct EventRecord {
    std::string key, url, title, body, organiser;
    std::optional<ParsedDate> start, end, published;
    json::Value author, thread;
    std::vector<std::string> links;
    std::string item_id, item_kind, collected_via, revision, language;
    json::Value community, media, engagement, provider, reach, place;
    std::optional<double> fetched_at;
    std::optional<std::string> authored_links_revision;
    bool withdrawn = false;
    bool defer_validators = false;
    bool authoritative_revision = false;  // The reader already computed the complete version digest.
};

json::Array records_of(const std::string& bytes, const RecordsMapping& mapping);
json::Value jsonp_document(const std::string& bytes);
json::Array records_in(const json::Value& document, const RecordsMapping& mapping);
std::vector<const json::Value*> record_fields(const json::Value& document, const std::string& path, bool required);
bool record_missing(const json::Value& row, const RecordsMapping& mapping);
EventRecord read_record(const json::Value& row, const RecordsMapping& mapping, const std::string& zone,
                        const std::string& seed_url);

}  // namespace ghn
