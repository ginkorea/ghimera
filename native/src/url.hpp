// URLs as Python's urllib.parse splits and joins them (RFC 3986 resolution).
#pragma once
#include <string>
#include <vector>

namespace ghn {

struct Url {
    std::string scheme, netloc, path, query, fragment;
    bool has_query = false, has_fragment = false;
    std::string hostname() const;  // lower-cased, brackets and userinfo removed
    int port() const;              // -1 when absent
};

Url url_split(const std::string& url);
// One decoding pass returning raw bytes. A plus remains a plus.
std::string percent_decoded(const std::string& text);
std::string url_unsplit(const Url& u);
std::string url_join(const std::string& base, const std::string& ref);
std::string url_defrag(const std::string& url);
std::string url_host(const std::string& url);
// "https://example.org:443", the port always said; empty for what is no such address.
std::string url_origin(const std::string& url);
// Scheme and host lower-cased, default port and fragment dropped, query kept, path "/" when empty.
std::string canonical_url(const std::string& url);
bool is_http_url(const std::string& url);
// Absolute HTTP(S) link evidence with no userinfo or raw ASCII control characters.
bool is_authored_http_url(const std::string& url);
// Host of a credential-free HTTP(S) URL on its standard port. DNS is checked on fetch.
std::string public_http_host(const std::string& url);
// Scheme and authority of the same URL, with the default port omitted.
std::string public_http_origin(const std::string& url);
// Absolute links authored in a plain-text post. These are evidence, not navigation targets.
std::vector<std::string> plain_http_links(const std::string& text);
void append_http_links(std::vector<std::string>& links, const std::vector<std::string>& candidates, size_t limit);

}  // namespace ghn
