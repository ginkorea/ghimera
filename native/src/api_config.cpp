#include "api_config.hpp"
#include <algorithm>

#include "rx.hpp"
#include "spec_checks.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
using strict::Model;
using strict::refuse;

ApiRecipe read_api(const json::Value& raw, const std::string& where, const std::string& url, json::Value& out,
                   bool mapped) {
    Model m(raw, where);
    ApiRecipe a;
    a.cursor_path = m.str("cursor_path", "");
    a.cursor_parameter = m.str("cursor_parameter", "");
    a.cursor_error_path = m.str("cursor_error_path", "");
    a.cursor_errors = m.strs("cursor_errors");
    a.credential_env = m.str("credential_env", "");
    a.credential_header = m.str("credential_header", "");
    a.credential_prefix = m.str("credential_prefix", "");
    a.quota_scope = m.str("quota_scope", "");
    a.quota_timezone = m.str("quota_timezone", "UTC");
    a.daily_units = static_cast<int>(m.integer("daily_units", 0, 0, 1000000000));
    a.request_units = static_cast<int>(m.integer("request_units", 1, 1, 1000000));
    a.reserve_units = static_cast<int>(m.integer("reserve_units", 0, 0, 1000000000));
    a.quota_error_path = m.str("quota_error_path", "");
    a.quota_errors = m.strs("quota_errors");
    static const Regex name("\\A[A-Za-z_][A-Za-z0-9_]{0,95}\\z");
    static const Regex header("\\A(?:authorization|x-[a-z0-9-]{1,60})\\z");
    static const Regex path("\\A[A-Za-z_][A-Za-z0-9_]*(?:[.][A-Za-z_][A-Za-z0-9_]*)*\\z");
    static const Regex list_path("\\A[A-Za-z_][A-Za-z0-9_]*(?:\\[\\])?(?:[.][A-Za-z_][A-Za-z0-9_]*(?:\\[\\])?)*\\z");
    if (mapped) {
        if (m.get("pagination")) {
            a.pagination = m.literal("pagination", "cursor", {"cursor", "page", "offset", "next"});
            if (a.cursor_path.empty()) refuse(where + ".pagination", "requires cursor_path and cursor_parameter");
        }
        if (m.get("max_stale_pages")) a.max_stale_pages = static_cast<int>(m.integer("max_stale_pages", 2, 1, 100));
        if (m.get("children_path")) {
            a.children_path = m.str("children_path", "", true);
            if (!path.search(a.children_path)) refuse(where + ".children_path", "expected a dotted array path");
            a.max_children = static_cast<int>(m.integer("max_children", 1000, 1, 10000));
        }
        if (m.get("public_cursor")) {
            a.public_cursor = m.boolean("public_cursor", false);
            if (a.public_cursor && (a.cursor_path.empty() || !a.credential_env.empty() || !a.quota_scope.empty()))
                refuse(where + ".public_cursor", "requires an uncredentialed, unmetered paginated endpoint");
        }
    }
    const auto endpoint = url_split(url);
    if (url.size() > 4096 || public_http_host(url).empty() || endpoint.has_fragment || endpoint.scheme != "https")
        refuse(where, "API seeds require a credential-free HTTPS URL");
    if (a.cursor_path.empty() != a.cursor_parameter.empty() ||
        (!a.cursor_path.empty() && (!path.search(a.cursor_path) || !name.search(a.cursor_parameter))))
        refuse(where, "cursor_path and cursor_parameter are a pair of field names");
    if (a.cursor_error_path.empty() != a.cursor_errors.empty() ||
        (!a.cursor_error_path.empty() && (a.cursor_path.empty() || !list_path.search(a.cursor_error_path))))
        refuse(where, "cursor errors require a configured cursor and a complete error mapping");
    for (const auto& param : split(endpoint.query, '&'))
        if (!a.cursor_parameter.empty() && param.substr(0, param.find('=')) == a.cursor_parameter)
            refuse(where, "omit the cursor parameter from the seed URL");
    if (a.credential_env.empty() != a.credential_header.empty() ||
        (!a.credential_env.empty() &&
         (!name.search(a.credential_env) || !header.search(ascii_lower(a.credential_header)))) ||
        (!a.credential_prefix.empty() &&
         (a.credential_prefix != "Bearer " || ascii_lower(a.credential_header) != "authorization")))
        refuse(where, "credentials require an environment name and an Authorization or X- header");
    if (a.quota_scope.empty() != (a.daily_units == 0) ||
        (!a.quota_scope.empty() && (!id_pattern().search(a.quota_scope) || a.quota_scope.size() > 96 ||
                                    static_cast<long long>(a.request_units) + a.reserve_units > a.daily_units)) ||
        (a.quota_scope.empty() && a.reserve_units) || (a.quota_error_path.empty() != a.quota_errors.empty()) ||
        (!a.quota_error_path.empty() && (a.quota_scope.empty() || !list_path.search(a.quota_error_path))))
        refuse(where, "quota requires a scope, units, and a complete error mapping when configured");
    check_zone(a.quota_timezone, where + ".quota_timezone");
    m.finish();
    out = m.out();
    return a;
}

}  // namespace ghn
