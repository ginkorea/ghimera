#pragma once
#include "reader.hpp"

namespace ghn {

bool renders(const Site&, const Response&);
bool kept_by(const Selection&, const std::string& language, const std::string& text);
bool link_admitted(const Site&, const std::string& url);
json::Value provenance(const Spec&, const Site&, const std::string& user_agent,
                       const std::string& robots, const std::string& terms_id, double fetched_at);
json::Value http_record(const Response&, const std::string& charset, const std::string& body_sha, const IndexLink*);
std::string bcp47(const std::string& language);

}  // namespace ghn
