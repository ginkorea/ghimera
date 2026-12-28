#pragma once
#include "reader.hpp"

namespace ghn {

bool renders(const Site&, const Response&);
bool kept_by(const Selection&, const std::string& language, const std::string& text);
bool link_admitted(const Site&, const std::string& url);
struct ObservationFields {
    const std::string& kind;
    int version;
    bool withdrawn;
    const std::string& digest;
    const std::string& body_sha;
    const std::string& method;
    const std::string& language_source;
    std::string published_raw;
    std::string precision;
    const std::string* link_text = nullptr;
    json::Value links{};
};

struct SourceOrigin {
    json::Value provenance;
    json::Value watch;
};

SourceOrigin source_origin(const Visit::RunState&, const Site&, const Got&, const Transport&, double fetched_at,
                           ObservationFields);
json::Value http_record(const Response&, const std::string& charset, const std::string& body_sha, const IndexLink*);
std::string bcp47(const std::string& language);

}  // namespace ghn
