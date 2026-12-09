// URLs as Python's urllib.parse splits and joins them (RFC 3986 resolution).
#pragma once
#include <string>

namespace ghn {

struct Url {
    std::string scheme, netloc, path, query, fragment;
    bool has_query = false, has_fragment = false;
    std::string hostname() const;  // lower-cased, brackets and userinfo removed
    int port() const;              // -1 when absent
};

Url url_split(const std::string& url);
std::string url_unsplit(const Url& u);
std::string url_join(const std::string& base, const std::string& ref);
std::string url_defrag(const std::string& url);
std::string url_host(const std::string& url);
// Scheme and host lower-cased, default port and fragment dropped, query kept, path "/" when empty.
std::string canonical_url(const std::string& url);
bool is_http_url(const std::string& url);

}  // namespace ghn
