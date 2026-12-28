#pragma once

#include "reader.hpp"

namespace ghn {
std::string publication_discovery_scope(const Spec&, const Site&);
std::string article_validator_binding(const std::string& url, const SeenItem&);
void read_pdf_text(Visit::RunState&, const RunnerOptions&, const Site&, const Response&, const std::string& url,
                   Extracted& article);
}  // namespace ghn
