#include "api_page.hpp"

#include <algorithm>
#include <charconv>

#include "api.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {
bool unreserved(const std::string& value) {
    return !value.empty() && value.size() <= 2048 &&
           value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._~-") ==
               std::string::npos;
}

// A published next link may change only the declared parameter. Reconstruct
// every request from the approved endpoint, never from publisher authority.
std::string link_token(const Seed& seed, const std::string& url) {
    auto prefix = seed.url + (seed.url.find('?') == std::string::npos ? "?" : "&") + seed.api->cursor_parameter + "=";
    if (!url.starts_with(prefix)) return {};
    auto token = url.substr(prefix.size());
    return unreserved(token) ? token : "";
}

std::string continuation(const Seed& seed, const json::Value& document) {
    const auto& api = *seed.api;
    if (api.cursor_path.empty()) return {};
    const auto tokens = record_fields(document, api.cursor_path, false);
    if (tokens.empty() || tokens.front()->is_null()) return {};
    const auto& field = *tokens.front();
    if (api.pagination == "page" || api.pagination == "offset") {
        if (!field.is_int() || field.as_int() < (api.pagination == "page" ? 1 : 0))
            throw std::invalid_argument("expected a nonnegative continuation position");
        return std::to_string(field.as_int());
    }
    if (!field.is_string()) throw std::invalid_argument("expected a continuation string");
    auto token = field.as_string();
    if (token.empty()) return {};
    if (api.pagination == "next") {
        if (token.size() > 8192 || token.find_first_of("\r\n\t\\#") != std::string::npos)
            throw std::invalid_argument("invalid next link");
        token = link_token(seed, url_join(seed.url, token));
        if (token.empty()) throw std::invalid_argument("next link changes the approved endpoint or parameters");
    }
    if (token.size() > 2048 || (api.public_cursor && !unreserved(token)))
        throw std::invalid_argument("invalid continuation token");
    return token;
}
}  // namespace

bool api_stalled(json::Value& progress, const json::Array& rows, int maximum) {
    if (!maximum) return false;
    // Re-reading a familiar first page is progress in a new walk. A newer
    // version may still be on a later page after a boundary shift or reset.
    if (!progress.has("recent")) progress.set("recent", json::Value::array());
    auto& recent = progress.find("recent")->as_array();
    const auto signature = sha256_hex(canonical_bytes(rows));
    const bool repeated = rows.empty() || std::ranges::any_of(recent, [&](const auto& digest) {
                              return digest.as_string() == signature;
                          });
    if (!repeated) {
        if (recent.size() >= 100) recent.erase(recent.begin());
        recent.emplace_back(signature);
    }
    const auto stale = repeated ? progress.integer("stale") + 1 : 0;
    progress.set("stale", stale);
    return stale >= maximum;
}

bool public_continuation(const Seed& seed, const std::string& url) {
    if (!seed.api || !seed.api->public_cursor) return false;
    const auto token = link_token(seed, url);
    if (token.empty()) return false;
    if (seed.api->pagination == "page" || seed.api->pagination == "offset") {
        long long position = 0;
        const auto result = std::from_chars(token.data(), token.data() + token.size(), position);
        return result.ec == std::errc{} && position >= (seed.api->pagination == "page" ? 1 : 0) &&
               std::to_string(position) == token;
    }
    return true;
}

ApiPage api_page(const Seed& seed, const std::string& bytes, const std::string& zone) {
    const auto& api = *seed.api;
    const auto& mapping = *seed.records;
    if (utf8_sanitize(bytes) != bytes) throw std::invalid_argument("expected UTF-8 JSON");
    const auto document = json::parse(starts_with(bytes, "\xEF\xBB\xBF") ? bytes.substr(3) : bytes);
    ApiPage page;
    page.next = continuation(seed, document);
    auto rows = records_in(document, mapping);
    if (api.children_path.empty()) {
        page.rows = std::move(rows);
        return page;
    }
    for (auto& row : rows) {
        page.rows.push_back(std::move(row));
        const auto& parent = page.rows.back();
        const auto groups = record_fields(parent, api.children_path, false);
        if (groups.empty() || groups.front()->is_null()) continue;
        if (record_missing(parent, mapping) || !groups.front()->is_array())
            throw std::invalid_argument("invalid child array or missing parent");
        const auto id = read_record(parent, mapping, zone, seed.url).key;
        if (groups.front()->size() > static_cast<size_t>(api.max_children) - page.parents.size())
            throw std::invalid_argument("child limit exceeded");
        // The source array belongs to the parent inside rows, which can move as we append.
        const auto children = groups.front()->as_array();
        for (const auto& child : children) {
            if (!child.is_object()) throw std::invalid_argument("invalid child");
            const auto parsed = read_record(child, mapping, zone, seed.url);
            const auto declared = parsed.thread.str("parent_id");
            if (parsed.key == id || (!declared.empty() && declared != id))
                throw std::invalid_argument("invalid child identity or contradictory parent");
            page.parents.emplace(page.rows.size(), id);
            page.rows.push_back(child);
        }
    }
    return page;
}

void bind_api_parent(EventRecord& item, const ApiPage& page, size_t index) {
    const auto parent = page.parents.find(index);
    if (parent == page.parents.end()) return;
    if (item.provider.is_null()) item.provider = json::Value::object();
    if (item.thread.is_null()) item.thread = json::Value::object();
    if (item.thread.has("parent_id") && !item.thread.str("parent_id").empty() &&
        item.thread.str("parent_id") != parent->second)
        throw std::invalid_argument("child record names a different parent");
    if (!item.thread.has("post_id")) item.thread.set("post_id", item.key);
    item.thread.set("parent_id", parent->second);
    item.provider.set("api_parent_record_key", parent->second);
}
}  // namespace ghn
