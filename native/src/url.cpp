#include "url.hpp"

#include <cctype>
#include <vector>

#include "util.hpp"

namespace ghn {

Url url_split(const std::string& url) {
    Url u;
    std::string rest = url;
    // scheme: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"
    size_t colon = rest.find(':');
    if (colon != std::string::npos && colon > 0 && std::isalpha(static_cast<unsigned char>(rest[0]))) {
        bool ok = true;
        for (size_t i = 0; i < colon; ++i) {
            char c = rest[i];
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '-' || c == '.')) { ok = false; break; }
        }
        if (ok) {
            u.scheme = ascii_lower(rest.substr(0, colon));
            rest = rest.substr(colon + 1);
        }
    }
    if (starts_with(rest, "//")) {
        size_t end = rest.find_first_of("/?#", 2);
        u.netloc = rest.substr(2, end == std::string::npos ? std::string::npos : end - 2);
        rest = end == std::string::npos ? "" : rest.substr(end);
    }
    size_t hash = rest.find('#');
    if (hash != std::string::npos) {
        u.fragment = rest.substr(hash + 1);
        u.has_fragment = true;
        rest = rest.substr(0, hash);
    }
    size_t q = rest.find('?');
    if (q != std::string::npos) {
        u.query = rest.substr(q + 1);
        u.has_query = true;
        rest = rest.substr(0, q);
    }
    u.path = rest;
    return u;
}

std::string Url::hostname() const {
    std::string h = netloc;
    size_t at = h.rfind('@');
    if (at != std::string::npos) h = h.substr(at + 1);
    if (!h.empty() && h[0] == '[') {
        size_t close = h.find(']');
        return ascii_lower(h.substr(1, close == std::string::npos ? std::string::npos : close - 1));
    }
    size_t colon = h.rfind(':');
    if (colon != std::string::npos) h = h.substr(0, colon);
    return ascii_lower(h);
}

int Url::port() const {
    std::string h = netloc;
    size_t at = h.rfind('@');
    if (at != std::string::npos) h = h.substr(at + 1);
    size_t close = h.rfind(']');
    size_t colon = h.rfind(':');
    if (colon == std::string::npos || (close != std::string::npos && colon < close)) return -1;
    std::string digits = h.substr(colon + 1);
    if (digits.empty()) return -1;
    for (char c : digits)
        if (!std::isdigit(static_cast<unsigned char>(c))) return -1;
    return std::stoi(digits);
}

std::string url_unsplit(const Url& u) {
    std::string out;
    if (!u.scheme.empty()) out += u.scheme + ":";
    if (!u.netloc.empty() || u.scheme == "http" || u.scheme == "https") {
        if (!u.netloc.empty() || !u.path.empty()) out += "//" + u.netloc;
        if (!u.path.empty() && u.path[0] != '/') out += "/";
    }
    out += u.path;
    if (!u.query.empty()) out += "?" + u.query;
    if (!u.fragment.empty()) out += "#" + u.fragment;
    return out;
}

namespace {

std::string remove_dot_segments(const std::string& path) {
    std::vector<std::string> out;
    std::vector<std::string> parts = split(path, '/');
    bool absolute = !path.empty() && path[0] == '/';
    for (size_t i = 0; i < parts.size(); ++i) {
        const std::string& seg = parts[i];
        bool last = i + 1 == parts.size();
        if (seg == ".") { if (last) out.push_back(""); continue; }
        if (seg == "..") {
            if (out.size() > (absolute ? 1u : 0u)) out.pop_back();
            if (last) out.push_back("");
            continue;
        }
        out.push_back(seg);
    }
    std::string joined = join(out, "/");
    if (absolute && (joined.empty() || joined[0] != '/')) joined = "/" + joined;
    return joined;
}

}  // namespace

std::string url_join(const std::string& base, const std::string& ref) {
    if (base.empty()) return ref;
    if (ref.empty()) return base;
    Url b = url_split(base);
    Url r = url_split(ref);
    Url t;
    if (!r.scheme.empty() && r.scheme != b.scheme) return ref;
    if (!r.scheme.empty() && !r.netloc.empty()) {
        t = r;
        t.path = remove_dot_segments(r.path);
        return url_unsplit(t);
    }
    t.scheme = b.scheme;
    if (!r.netloc.empty()) {
        t.netloc = r.netloc;
        t.path = remove_dot_segments(r.path);
        t.query = r.query;
    } else {
        t.netloc = b.netloc;
        if (r.path.empty()) {
            t.path = b.path;
            t.query = r.has_query ? r.query : b.query;
        } else {
            if (r.path[0] == '/') {
                t.path = remove_dot_segments(r.path);
            } else {
                std::string merged;
                if (!b.netloc.empty() && b.path.empty()) merged = "/" + r.path;
                else {
                    size_t slash = b.path.rfind('/');
                    merged = (slash == std::string::npos ? "" : b.path.substr(0, slash + 1)) + r.path;
                }
                t.path = remove_dot_segments(merged);
            }
            t.query = r.query;
        }
    }
    t.fragment = r.fragment;
    return url_unsplit(t);
}

std::string url_defrag(const std::string& url) {
    size_t hash = url.find('#');
    return hash == std::string::npos ? url : url.substr(0, hash);
}

std::string url_host(const std::string& url) { return url_split(url).hostname(); }

std::string canonical_url(const std::string& url) {
    Url u = url_split(url);
    std::string host = u.hostname();
    int port = u.port();
    if (port > 0 && !((u.scheme == "https" && port == 443) || (u.scheme == "http" && port == 80)))
        host += ":" + std::to_string(port);
    Url c;
    c.scheme = ascii_lower(u.scheme);
    c.netloc = host;
    c.path = u.path.empty() ? "/" : u.path;
    c.query = u.query;
    return url_unsplit(c);
}

bool is_http_url(const std::string& url) {
    Url u = url_split(url);
    return (u.scheme == "http" || u.scheme == "https") && !u.hostname().empty();
}

}  // namespace ghn
