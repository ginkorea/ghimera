#pragma once

#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {
struct ApiRecipe {
    std::string cursor_path, cursor_parameter, cursor_error_path;
    std::string credential_env, credential_header, credential_prefix;
    std::string quota_scope, quota_timezone = "UTC", quota_error_path;
    std::vector<std::string> quota_errors, cursor_errors;
    int daily_units = 0, request_units = 1, reserve_units = 0;
    std::string pagination = "cursor", children_path;
    int max_children = 1000, max_stale_pages = 0;
    bool public_cursor = false;
    bool operator==(const ApiRecipe&) const = default;
};

ApiRecipe read_api(const json::Value& raw, const std::string& where, const std::string& url, json::Value& out,
                   bool mapped = false);
}  // namespace ghn
