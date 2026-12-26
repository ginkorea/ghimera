#include "api.hpp"

#include <algorithm>

#include "records.hpp"
#include "schedule.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

std::string quota_day(const ApiRecipe& api, double now) {
    return utc_day(now + zone_offset(api.quota_timezone, now));
}

bool matches_error(const std::string& body, const std::string& path, const std::vector<std::string>& values) {
    if (values.empty()) return false;
    json::Value document;
    try { document = json::parse(body); }
    catch (const std::exception&) { return false; }
    for (const auto* value : record_fields(document, path, false))
        if (value->is_string() && std::find(values.begin(), values.end(), value->as_string()) != values.end())
            return true;
    return false;
}

}  // namespace

std::optional<std::string> read_api_secret(const std::string& binding) {
    if (binding.empty()) return std::string{};
    auto secret = env(binding.c_str());
    if (secret.empty() || secret.size() > 8192 ||
        std::any_of(secret.begin(), secret.end(), [](unsigned char c) { return c < ' ' || c == 127; }))
        return std::nullopt;
    return secret;
}

std::string api_url(const Seed& seed, const std::string& cursor) {
    if (cursor.empty()) return seed.url;
    return api_cursor_url(seed.url, seed.api->cursor_parameter, cursor);
}

std::string api_cursor_url(const std::string& endpoint, const std::string& parameter, const std::string& cursor,
                           bool replace) {
    if (cursor.empty()) return endpoint;
    static constexpr char hex[] = "0123456789ABCDEF";
    auto url = endpoint;
    if (replace) {
        auto parts = url_split(url);
        auto fields = split(parts.query, '&');
        std::erase_if(fields, [&](const auto& field) {
            return field.empty() || field.substr(0, field.find('=')) == parameter;
        });
        parts.query = join(fields, "&");
        parts.has_query = !parts.query.empty();
        url = url_unsplit(parts);
    }
    url += (url.find('?') == std::string::npos ? "?" : "&") + parameter + "=";
    for (const unsigned char c : cursor) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~') {
            url += static_cast<char>(c);
        } else {
            url += '%';
            url += hex[c >> 4];
            url += hex[c & 15];
        }
    }
    return url;
}

bool reserve_api_units(State& state, const ApiRecipe& api, double now, const std::function<bool()>& debit) {
    if (api.quota_scope.empty() && !debit) return true;
    const auto key = api.quota_scope.empty() ? "" : api.quota_scope + ":" + quota_day(api, now);
    bool reserved = false;
    state.transaction([&] {
        if (key.empty()) {
            reserved = debit();
            return;
        }
        if (state.control_get("api_quota_holds", key)) return;
        const auto held = state.control_get("api_quota_units", key);
        const auto imported = state.control_get("api_quota_imported_units", key);
        const auto used = held ? std::stoll(*held) : 0;
        const auto prior = imported ? std::stoll(*imported) : 0;
        if (used > api.daily_units - api.reserve_units - api.request_units - prior) return;
        if (debit && !debit()) return;
        state.control_set("api_quota_units", key, std::to_string(used + api.request_units));
        reserved = true;
    });
    return reserved;
}

bool hold_exhausted_api(State& state, const ApiRecipe& api, int status, const std::string& response, double now) {
    if (status != 400 && status != 403 && status != 429) return false;
    if (!matches_error(response, api.quota_error_path, api.quota_errors)) return false;
    state.control_set("api_quota_holds", api.quota_scope + ":" + quota_day(api, now), "1");
    return true;
}

bool api_cursor_expired(const ApiRecipe& api, int status, const std::string& response) {
    return status == 410 || ((status == 400 || status == 404) &&
                             matches_error(response, api.cursor_error_path, api.cursor_errors));
}

}  // namespace ghn
