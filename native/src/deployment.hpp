#pragma once

#include "json.hpp"

namespace ghn {
namespace corpus {
struct CorpusConfig;
}
namespace research {
struct Recipe;
}
namespace deployment {
void isolator(const std::string& path);
void browser(const json::Value& policy);
void store(const corpus::CorpusConfig& config);
void research_tools(const research::Recipe& recipe, const std::string& documents);
json::Value storage();
json::Value operations(const json::Value& native, bool native_only, bool plugin, bool sealed_pages, bool publication,
                       bool delivery_queue, bool s3, const json::Value& service);
}  // namespace deployment
}  // namespace ghn
