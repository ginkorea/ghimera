#include "fetch.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <curl/curl.h>
#include <netdb.h>
#include <sys/socket.h>

#include <chrono>
#include <cstring>

#include "json.hpp"
#include "url.hpp"
#include "util.hpp"

#ifdef GHN_IMPERSONATE
extern "C" CURLcode curl_easy_impersonate(CURL* curl, const char* target, int default_headers);
#endif

namespace ghn {

std::string Response::content_type() const {
    return ascii_lower(py_strip(split(header("content-type"), ';')[0]));
}

std::string declared_user_agent() { return "ghimera-native/0.5.0 (+https://github.com/ginkorea/ghimera)"; }

std::string browser_user_agent() {
    return "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/145.0.0.0 Safari/537.36";
}

bool is_public_address(const std::string& ip) {
    unsigned char b[16];
    if (inet_pton(AF_INET, ip.c_str(), b) == 1) {
        unsigned a0 = b[0], a1 = b[1], a2 = b[2];
        if (a0 == 0 || a0 == 10 || a0 == 127) return false;
        if (a0 == 100 && (a1 & 0xC0) == 64) return false;          // 100.64/10 shared
        if (a0 == 169 && a1 == 254) return false;                   // link-local
        if (a0 == 172 && (a1 & 0xF0) == 16) return false;           // 172.16/12
        if (a0 == 192 && a1 == 0 && (a2 == 0 || a2 == 2)) return false;  // 192.0.0/24, TEST-NET-1
        if (a0 == 192 && a1 == 88 && a2 == 99) return false;
        if (a0 == 192 && a1 == 168) return false;
        if (a0 == 198 && (a1 == 18 || a1 == 19)) return false;      // benchmarking
        if (a0 == 198 && a1 == 51 && a2 == 100) return false;       // TEST-NET-2
        if (a0 == 203 && a1 == 0 && a2 == 113) return false;        // TEST-NET-3
        if (a0 >= 224) return false;                                // multicast, reserved, broadcast
        return true;
    }
    if (inet_pton(AF_INET6, ip.c_str(), b) == 1) {
        bool all_zero = true;
        for (int k = 0; k < 15; ++k) all_zero &= b[k] == 0;
        if (all_zero && (b[15] == 0 || b[15] == 1)) return false;   // :: and ::1
        if (b[0] == 0xFF) return false;                             // multicast
        if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) return false;    // fe80::/10
        if ((b[0] & 0xFE) == 0xFC) return false;                    // fc00::/7
        if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0D && b[3] == 0xB8) return false;  // documentation
        bool mapped = true;
        for (int k = 0; k < 10; ++k) mapped &= b[k] == 0;
        if (mapped && b[10] == 0xFF && b[11] == 0xFF) {
            char v4[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, b + 12, v4, sizeof v4);
            return is_public_address(v4);
        }
        if (b[0] == 0x01 && b[1] == 0 && b[2] == 0 && b[3] == 0 && b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0)
            return false;  // 100::/64 discard
        return true;
    }
    return false;
}

std::vector<std::string> resolve_public(const std::string& host, int port, bool allow_private) {
    struct addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int rc = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
    if (rc != 0) throw FetchError("dns: " + host + ": " + gai_strerror(rc));
    std::vector<std::string> out;
    for (auto* ai = res; ai; ai = ai->ai_next) {
        char buf[INET6_ADDRSTRLEN] = {0};
        if (ai->ai_family == AF_INET)
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(ai->ai_addr)->sin_addr, buf, sizeof buf);
        else if (ai->ai_family == AF_INET6)
            inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(ai->ai_addr)->sin6_addr, buf, sizeof buf);
        else
            continue;
        std::string ip = buf;
        if (!allow_private && !is_public_address(ip)) {
            freeaddrinfo(res);
            throw FetchError("guard: " + host + " resolves to non-public " + ip);
        }
        if (std::find(out.begin(), out.end(), ip) == out.end()) out.push_back(ip);
    }
    freeaddrinfo(res);
    if (out.empty()) throw FetchError("dns: " + host + ": no address");
    return out;
}

namespace {

struct Sink {
    std::string body;
    long long max_bytes = 0;
    bool truncated = false;
    std::map<std::string, std::string> headers;
};

size_t on_body(char* data, size_t size, size_t n, void* user) {
    auto* s = static_cast<Sink*>(user);
    size_t len = size * n;
    long long room = s->max_bytes - static_cast<long long>(s->body.size());
    if (room <= 0) {
        s->truncated = true;
        return 0;  // abort the transfer: the body is cut at max_bytes
    }
    if (static_cast<long long>(len) > room) {
        s->body.append(data, static_cast<size_t>(room));
        s->truncated = true;
        return 0;
    }
    s->body.append(data, len);
    return len;
}

size_t on_header(char* data, size_t size, size_t n, void* user) {
    auto* s = static_cast<Sink*>(user);
    std::string line(data, size * n);
    if (starts_with(line, "HTTP/")) {
        s->headers.clear();  // a new response (after 100-continue or similar)
        return size * n;
    }
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        std::string name = ascii_lower(py_strip(line.substr(0, colon)));
        std::string value = py_strip(line.substr(colon + 1));
        s->headers[name] = value;
    }
    return size * n;
}

thread_local CURL* t_handle = nullptr;

CURL* handle() {
    if (!t_handle) t_handle = curl_easy_init();
    else curl_easy_reset(t_handle);
    return t_handle;
}

}  // namespace

CurlTransport::CurlTransport() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

bool CurlTransport::impersonation_built() {
#ifdef GHN_IMPERSONATE
    return true;
#else
    return false;
#endif
}

std::string CurlTransport::impersonation(const std::string& profile) const {
    return impersonation_built() ? profile : "none";
}

Response CurlTransport::get(const FetchRequest& req) {
    auto started = std::chrono::steady_clock::now();
    std::string current = req.url;
    std::vector<std::pair<std::string, std::string>> sent = req.headers;
    bool has_lang = false;
    for (const auto& h : sent) has_lang |= ascii_lower(h.first) == "accept-language";
    if (!req.accept_language.empty() && !has_lang) sent.emplace_back("Accept-Language", req.accept_language);
    std::vector<std::string> hops;
    for (int hop = 0; hop <= req.max_redirects; ++hop) {
        Url u = url_split(current);
        if ((u.scheme != "http" && u.scheme != "https") || u.hostname().empty())
            throw FetchError("guard: " + current + " is not an http(s) URL");
        int port = u.port() > 0 ? u.port() : (u.scheme == "https" ? 443 : 80);
        std::vector<std::string> addresses = resolve_public(u.hostname(), port, allow_private_);
        CURL* h = handle();
        Sink sink;
        sink.max_bytes = req.max_bytes;
        struct curl_slist* headers = nullptr;
        struct curl_slist* resolve = nullptr;
        std::string pin = u.hostname() + ":" + std::to_string(port) + ":" + join(addresses, ",");
        resolve = curl_slist_append(resolve, pin.c_str());
#ifdef GHN_IMPERSONATE
        if (!req.declared_ua) curl_easy_impersonate(h, req.profile.c_str(), 1);
#endif
        if (req.declared_ua) {
            headers = curl_slist_append(headers, ("User-Agent: " + declared_user_agent()).c_str());
        } else if (!impersonation_built()) {
            headers = curl_slist_append(headers, ("User-Agent: " + browser_user_agent()).c_str());
            headers = curl_slist_append(headers, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
        }
        for (const auto& [k, v] : sent) headers = curl_slist_append(headers, (k + ": " + v).c_str());
        std::string cookie;
        for (const auto& [k, v] : req.cookies) cookie += (cookie.empty() ? "" : "; ") + k + "=" + v;
        curl_easy_setopt(h, CURLOPT_URL, current.c_str());
        curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(h, CURLOPT_RESOLVE, resolve);
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
        curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(h, CURLOPT_PROXY, "");  // no proxy is inherited from the environment
        curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, static_cast<long>(req.timeout * 1000));
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::min(req.timeout, 20.0) * 1000));
        curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_body);
        curl_easy_setopt(h, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, on_header);
        curl_easy_setopt(h, CURLOPT_HEADERDATA, &sink);
        curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
        if (!cookie.empty()) curl_easy_setopt(h, CURLOPT_COOKIE, cookie.c_str());
        CURLcode rc = curl_easy_perform(h);
        long status = 0;
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
        curl_slist_free_all(headers);
        curl_slist_free_all(resolve);
        if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && sink.truncated))
            throw FetchError(std::string("curl: ") + curl_easy_strerror(rc));
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) &&
            !sink.headers["location"].empty()) {
            hops.push_back(current);
            current = url_join(current, sink.headers["location"]);
            sent.erase(std::remove_if(sent.begin(), sent.end(), [](const auto& kv) {
                           std::string k = ascii_lower(kv.first);
                           return k == "if-none-match" || k == "if-modified-since";
                       }),
                       sent.end());
            continue;
        }
        Response r;
        r.url = req.url;
        r.final_url = current;
        r.status = static_cast<int>(status);
        r.headers = std::move(sink.headers);
        r.body = std::move(sink.body);
        r.truncated = sink.truncated;
        r.hops = hops;
        r.elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        return r;
    }
    throw FetchError("redirects: more than " + std::to_string(req.max_redirects) + " hops from " + req.url);
}

}  // namespace ghn

namespace ghn {

RecordingTransport::RecordingTransport(Transport& inner, std::string dir) : inner_(inner), dir_(std::move(dir)) {
    make_dirs(dir_ + "/bodies", 0700);
}

Response RecordingTransport::get(const FetchRequest& request) {
    Response r = inner_.get(request);
    std::string digest = sha256_hex(r.body);
    std::lock_guard<std::mutex> g(mu_);
    create_exclusive(dir_ + "/bodies/" + digest, r.body, 0600);
    json::Value line = json::Value::object();
    line.set("url", request.url);
    line.set("final_url", r.final_url);
    line.set("status", r.status);
    json::Value h = json::Value::object();
    for (const auto& [k, v] : r.headers) h.set(k, v);
    line.set("headers", h);
    line.set("body", digest);
    std::string text = json::dump(line) + "\n";
    std::string path = dir_ + "/index.jsonl";
    FILE* f = std::fopen(path.c_str(), "a");
    if (f) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
    return r;
}

ReplayTransport::ReplayTransport(const std::string& dir) : dir_(dir) {
    for (const auto& line : split(read_file(dir + "/index.jsonl"), '\n')) {
        if (line.empty()) continue;
        json::Value v = json::parse(line);
        index_[v.str("url")] = {static_cast<int>(v.integer("status")), v.str("body")};
        auto& h = headers_[v.str("url")];
        h.clear();
        if (const json::Value* hs = v.find("headers"))
            for (const auto& [k, x] : hs->members()) h[k] = x.as_string();
    }
}

Response ReplayTransport::get(const FetchRequest& request) {
    Response r;
    r.url = request.url;
    r.final_url = request.url;
    auto it = index_.find(request.url);
    if (it == index_.end()) {
        r.status = 404;
        r.headers["content-type"] = "text/html";
        return r;
    }
    r.status = it->second.first;
    r.headers = headers_[request.url];
    r.body = read_file(dir_ + "/bodies/" + it->second.second);
    return r;
}

}  // namespace ghn
