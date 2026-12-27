#pragma once
#include "spec.hpp"
namespace ghn::artifacts {
json::Value validate(const json::Value&, const std::string& url, const std::string& where);
void check_site(const Spec&, const Site&, const Seed&);
bool needs_originals(const Spec&);
bool verify_reference(const json::Value& settings, const char* directory = nullptr);
void check_transfer(const json::Value&, long long requests, long long bytes, const std::string& where);
bool safe_name(const std::string& name);
}  // namespace ghn::artifacts
