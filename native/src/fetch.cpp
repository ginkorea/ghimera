#include "compat/external.hpp"
#include "fetch.hpp"

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <curl/curl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <set>

#include "item.hpp"
#include "json.hpp"
#include "rx.hpp"
#include "tor.hpp"
#include "url.hpp"
#include "util.hpp"

#ifdef GHN_IMPERSONATE
extern "C" CURLcode curl_easy_impersonate(CURL* curl, const char* target, int default_headers);
#endif

namespace ghn {

std::string Response::content_type() const {
    return ascii_lower(py_strip(split(header("content-type"), ';')[0]));
}

std::string declared_user_agent() {
    return std::string("ghimera-native/") + kVersion + " (+" + compat::external::project_url + ")";
}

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

using Steady = std::chrono::steady_clock;

struct Sink {
    std::string body;
    uint64_t max_bytes = 0, bytes = 0;
    bool truncated = false;
    std::FILE* output = nullptr;
    ResponseBodySink* body_sink = nullptr;
    bool stream_ok = false;
    std::map<std::string, std::string> headers;
    std::vector<std::pair<std::string, std::string>> header_list;
    bool keep_header_list = false;
    const std::function<bool()>* cancelled = nullptr;
    bool interrupted = false;
    uint64_t max_header_bytes = 0, header_bytes = 0;
    const EventStreamWindow* event_stream = nullptr;
    double stream_idle = 0;
    Steady::time_point connected, last_body, requested;
    bool stream_complete = false;
};

bool event_stream_type(const std::map<std::string, std::string>& headers) {
    const auto type = headers.find("content-type");
    const auto encoding = headers.find("content-encoding");
    return type != headers.end() && ascii_lower(py_strip(type->second.substr(0, type->second.find(';')))) == "text/event-stream" &&
           (encoding == headers.end() || ascii_lower(encoding->second) == "identity");
}

int transfer_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto& sink = *static_cast<Sink*>(user);
    if (sink.cancelled && (*sink.cancelled)()) {
        sink.interrupted = true;
        return 1;
    }
    if (!sink.event_stream) return 0;
    if (sink.event_stream->cancelled && sink.event_stream->cancelled()) return 1;
    const auto now = Steady::now();
    if (!sink.connected.time_since_epoch().count())
        return std::chrono::duration<double>(now - sink.requested).count() >= sink.stream_idle;
    const auto duration = std::chrono::duration<double>(now - sink.connected).count();
    const auto gap = std::chrono::duration<double>(now - sink.last_body).count();
    if (gap - std::max(0.0, duration - sink.event_stream->seconds) >= sink.stream_idle) return 1;
    if (duration < sink.event_stream->seconds) return 0;
    sink.stream_complete = sink.bytes > 0;
    return 1;
}

size_t on_body(char* data, size_t size, size_t n, void* user) {
    auto* s = static_cast<Sink*>(user);
    const size_t len = size * n;
    if (s->event_stream && s->stream_ok) {
        if (transfer_progress(user, 0, 0, 0, 0)) return 0;
        s->last_body = Steady::now();
    }
    const auto limit = s->body_sink && !s->stream_ok ? std::min<uint64_t>(s->max_bytes, 64 * 1024) : s->max_bytes;
    const auto kept = static_cast<size_t>(std::min<uint64_t>(len, limit - s->bytes));
    if (s->body_sink && s->stream_ok) {
        try {
            if (!s->body_sink->write(std::string_view(data, kept))) {
                s->truncated = true;
                return 0;
            }
        } catch (...) {
            s->truncated = true;
            return 0;
        }
    } else if (s->output) {
        if (std::fwrite(data, 1, kept, s->output) != kept) return 0;
        constexpr size_t preview_bytes = 4096;
        s->body.append(data, std::min(kept, preview_bytes - s->body.size()));
    } else {
        s->body.append(data, kept);
    }
    s->bytes += kept;
    s->truncated = kept < len;
    return s->truncated ? 0 : len;
}

size_t on_header(char* data, size_t size, size_t n, void* user) {
    auto* s = static_cast<Sink*>(user);
    std::string line(data, size * n);
    s->header_bytes += line.size();
    if (s->max_header_bytes && s->header_bytes > s->max_header_bytes) return 0;
    if (starts_with(line, "HTTP/")) {
        s->headers.clear();  // a new response (after 100-continue or similar)
        s->header_list.clear();
        const auto code = line.find(' ');
        s->stream_ok = code != std::string::npos && line.substr(code + 1, 3) == "200";
        return size * n;
    }
    if (s->event_stream && s->stream_ok && (line == "\r\n" || line == "\n") && !s->connected.time_since_epoch().count()) {
        s->stream_ok = event_stream_type(s->headers);
        if (s->stream_ok) {
            s->connected = s->last_body = Steady::now();
            try { s->body_sink->begin(now_seconds()); }
            catch (...) { s->stream_ok = false; s->truncated = true; return 0; }
        }
    }
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        std::string name = ascii_lower(py_strip(line.substr(0, colon)));
        std::string value = py_strip(line.substr(colon + 1));
        if (s->keep_header_list && name != "set-cookie" && name != "set-cookie2")
            s->header_list.emplace_back(name, value);
        if (name == "link" && s->headers.contains(name))
            s->headers[name] += ", " + value;
        else
            s->headers[name] = value;
    }
    return size * n;
}

using CurlHandle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

CURL* handle() {
    // Reuse the connection cache on this thread and release it when the worker exits.
    thread_local CurlHandle cached(nullptr, curl_easy_cleanup);
    if (cached) curl_easy_reset(cached.get());
    else cached.reset(curl_easy_init());
    if (!cached) throw FetchError("cannot initialize HTTP transport");
    return cached.get();
}

}  // namespace

StreamOpen Transport::open_text_stream(const StreamRequest&) {
    throw FetchError("text stream transport unavailable");
}

#if LIBCURL_VERSION_NUM >= 0x080B00
namespace {

using StreamClock = std::chrono::steady_clock;

bool stream_cancelled(const StreamRequest& req) {
    return req.cancelled && req.cancelled();
}

int stream_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    return stream_cancelled(*static_cast<const StreamRequest*>(user)) ? 1 : 0;
}

class CurlTextStream : public TextStream {
public:
    CurlTextStream(CurlHandle handle, StreamRequest request, curl_socket_t socket)
        : handle_(std::move(handle)), request_(std::move(request)), socket_(socket),
          end_(StreamClock::now() + std::chrono::duration<double>(request_.duration_seconds)) {}

    std::optional<std::string_view> next() override {
        data_.clear();
        std::chrono::time_point<StreamClock, std::chrono::duration<double>> idle =
            StreamClock::now() + std::chrono::duration<double>(request_.idle_seconds);
        while (!stream_cancelled(request_)) {
            const double seconds = (std::min(end_, idle) - StreamClock::now()).count();
            if (seconds <= 0) return std::nullopt;
            std::array<char, 16384> block;
            const curl_ws_frame* frame = nullptr;
            size_t n = 0;
            const auto result = curl_ws_recv(handle_.get(), block.data(), block.size(), &n, &frame);
            if (result == CURLE_AGAIN) {
                pollfd ready{socket_, POLLIN, 0};
                if (poll(&ready, 1, static_cast<int>(std::clamp(seconds * 1000, 1.0, 100.0))) < 0 &&
                    errno != EINTR) throw FetchError("stream socket poll failed");
                continue;
            }
            if (result == CURLE_GOT_NOTHING) return std::nullopt;
            if (result != CURLE_OK || !frame) throw FetchError("stream receive failed");
            if (frame->flags & CURLWS_CLOSE) return std::nullopt;
            if (frame->flags & (CURLWS_PING | CURLWS_PONG)) continue;
            if (!(frame->flags & CURLWS_TEXT)) throw FetchError("expected a text stream message");
            if (n > request_.max_message_bytes - data_.size() ||
                frame->bytesleft > static_cast<curl_off_t>(request_.max_message_bytes - data_.size() - n))
                throw FetchError("stream message is too large");
            data_.append(block.data(), n);
            if (frame->bytesleft == 0 && !(frame->flags & CURLWS_CONT)) return data_;
        }
        return std::nullopt;
    }

private:
    CurlHandle handle_;
    StreamRequest request_;
    curl_socket_t socket_;
    std::chrono::time_point<StreamClock, std::chrono::duration<double>> end_;
    std::string data_;
};

}  // namespace
#endif

CurlTransport::CurlTransport() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

void CurlTransport::declare_test_server(const std::string& address) {
    static const Regex form(R"(\A\[?([0-9A-Fa-f.:]+?)\]?:([0-9]{1,5})\z)");
    const auto match = form.search(address);
    unsigned char bytes[16];
    const auto host = match ? match->group(1) : "";
    const int port = match ? std::stoi(match->group(2)) : 0;
    if (port < 1 || port > 65535 || (inet_pton(AF_INET, host.c_str(), bytes) != 1 && inet_pton(AF_INET6, host.c_str(), bytes) != 1))
        throw std::invalid_argument("a test server is an address and port, like 127.0.0.1:8080");
    test_servers_.emplace_back(host, port);
}

std::vector<std::string> CurlTransport::resolve(const std::string& host, int port) const {
    if (test_servers_.empty()) return resolve_public(host, port, allow_private_);
    auto found = resolve_public(host, port, true);
    for (const auto& address : found)
        if (std::find(test_servers_.begin(), test_servers_.end(), std::pair{address, port}) == test_servers_.end())
            throw FetchError("guard: " + host + " is " + address + " port " + std::to_string(port) + ", which is not the declared test server");
    return found;
}

bool CurlTransport::text_streams() const {
#if LIBCURL_VERSION_NUM >= 0x080B00
    const auto* version = curl_version_info(CURLVERSION_NOW);
    if (version->version_num < 0x080B00) return false;
    for (auto protocol = version->protocols; *protocol; ++protocol)
        if (std::string_view(*protocol) == "wss") return true;
#endif
    return false;
}

StreamOpen CurlTransport::open_text_stream(const StreamRequest& req) {
#if LIBCURL_VERSION_NUM >= 0x080B00
    if (!text_streams()) return Transport::open_text_stream(req);
    if (stream_cancelled(req)) return {};
    auto url = url_split(req.url);
    const bool local_test = allow_private_ && url.scheme == "http" && url.hostname() == "127.0.0.1";
    if (!local_test && (url.scheme != "https" || public_http_host(req.url).empty()))
        throw FetchError("guard: stream requires a public HTTPS endpoint");
    const auto host = url.hostname();
    const auto port = url.port() > 0 ? url.port() : 443;
    const auto addresses = resolve(host, port);
    url.scheme = local_test ? "ws" : "wss";
    const auto target = url_unsplit(url);
    const auto pin = host + ":" + std::to_string(port) + ":" + join(addresses, ",");
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> resolve(curl_slist_append(nullptr, pin.c_str()),
                                                                    curl_slist_free_all);
    CurlHandle handle(curl_easy_init(), curl_easy_cleanup);
    if (!resolve || !handle) throw FetchError("cannot initialize stream");
    const auto h = handle.get();
    double seconds = req.request_time ? std::min(req.connect_seconds, req.request_time()) : req.connect_seconds;
    if (seconds < 0.001) return {};
    auto ua = declared_user_agent();
    Sink sink;
    curl_easy_setopt(h, CURLOPT_URL, target.c_str());
    curl_easy_setopt(h, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(h, CURLOPT_RESOLVE, resolve.get());
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, local_test ? "ws" : "wss");
    curl_easy_setopt(h, CURLOPT_PROXY, "");
    curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(h, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, static_cast<long>(seconds * 1000));
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &sink);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, stream_progress);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, &req);
    const auto result = curl_easy_perform(h);
    StreamOpen opened;
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    opened.status = static_cast<int>(status);
    if (auto retry = sink.headers.find("retry-after"); retry != sink.headers.end())
        opened.retry_after = retry->second;
    if (status != 0 && status != 101) return opened;
    if (result == CURLE_ABORTED_BY_CALLBACK && stream_cancelled(req)) return {};
    curl_socket_t socket = CURL_SOCKET_BAD;
    if (result != CURLE_OK || status != 101 ||
        curl_easy_getinfo(h, CURLINFO_ACTIVESOCKET, &socket) != CURLE_OK || socket == CURL_SOCKET_BAD)
        throw FetchError("stream upgrade failed");
    // The connected socket needs none of the handshake's borrowed callback or DNS data.
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 1L);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, nullptr);
    curl_easy_setopt(h, CURLOPT_RESOLVE, nullptr);
    opened.connection = std::make_unique<CurlTextStream>(std::move(handle), req, socket);
    return opened;
#else
    return Transport::open_text_stream(req);
#endif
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

bool under_path(const std::string& path, const std::string& prefix) {
    // An encoded or dotted path could name something else to the server, so it never carries a session.
    if (path.find('%') != std::string::npos || path.find("..") != std::string::npos || path.find('\\') != std::string::npos)
        return false;
    const std::string at = path.empty() ? "/" : path;
    return at == prefix || (starts_with(at, prefix) && (ends_with(prefix, "/") || at[prefix.size()] == '/'));
}

bool impersonation_profile_known(const std::string& name) {
    static const std::set<std::string> known{
        "chrome99", "chrome99_android", "chrome100", "chrome101", "chrome104", "chrome107", "chrome110", "chrome116",
        "chrome119", "chrome120", "chrome123", "chrome124", "chrome131", "chrome131_android", "chrome133a", "chrome136",
        "chrome142", "chrome145", "chrome146", "chrome150", "chrome151", "chrome151_macos", "chrome152", "chrome152_macos",
        "edge99", "edge101", "firefox133", "firefox135", "firefox144", "firefox147", "firefox153", "firefox154", "firefox155",
        "okhttp4", "okhttp4_android", "safari15_3", "safari153", "safari15_5", "safari155", "safari17_0", "safari170",
        "safari17_2_ios", "safari172_ios", "safari18_0", "safari180", "safari18_0_ios", "safari180_ios", "safari18_4",
        "safari184", "safari18_4_ios", "safari184_ios", "safari26_0", "safari260", "safari26_0_1", "safari2601",
        "safari26_0_ios", "safari260_ios", "safari270", "safari270_ios", "tor145"};
    return known.contains(ascii_lower(name));
}

bool redirect_status(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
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
        if (req.cancelled && req.cancelled()) throw FetchInterrupted();
        Url u = url_split(current);
        if ((u.scheme != "http" && u.scheme != "https") || u.hostname().empty())
            throw FetchError("guard: " + current + " is not an http(s) URL");
        if (hop && req.allow_redirect && !req.allow_redirect(current))
            throw FetchError("guard: redirect is outside the acquisition scope");
        double timeout = req.timeout + (req.event_stream ? req.event_stream->seconds + 1 : 0);
        if (req.request_time) {
            timeout = std::min(timeout, req.request_time());
            if (timeout < 0.001) throw FetchError("guard: acquisition budget exhausted");
        }
        if (req.event_stream && (!req.body_sink || req.event_stream->seconds <= 0 || timeout <= req.event_stream->seconds))
            throw FetchError("guard: a complete event stream window does not fit the acquisition budget");
        int port = u.port() > 0 ? u.port() : (u.scheme == "https" ? 443 : 80);
        const bool proxied = !req.proxy.empty();
        if (!proxied && ends_with(u.hostname(), ".onion")) throw FetchError("guard: an onion address is only read through Tor");
        if (proxied) {
            // The name goes to the proxy unresolved. A literal address still may not be a private one.
            const auto literal = u.hostname();
            unsigned char bytes[16];
            if ((inet_pton(AF_INET, literal.c_str(), bytes) == 1 || inet_pton(AF_INET6, literal.c_str(), bytes) == 1) &&
                !is_public_address(literal)) throw FetchError("guard: " + literal + " is not a public address");
        }
        std::vector<std::string> addresses = proxied ? std::vector<std::string>{} : resolve(u.hostname(), port);
        auto proxy = req.proxy;
        static const std::string proxy_password = "ghimera";
        if (proxied && req.tor_check && !ends_with(u.hostname(), ".onion")) {
            const auto address = tor_resolve(proxy, req.isolation, proxy_password, u.hostname(), std::min(timeout, req.connect_timeout));
            if (!is_public_address(address)) throw FetchError("guard: " + u.hostname() + " is the non-public " + address + " through Tor");
            // The checked address is what Tor is asked for, so a second answer cannot differ from it.
            addresses.push_back(address);
            if (starts_with(proxy, "socks5h://")) proxy.erase(6, 1);
        }
        CURL* h = handle();
        Sink sink;
        sink.max_bytes = static_cast<uint64_t>(std::max(0LL, req.max_bytes));
        sink.keep_header_list = req.keep_header_list;
        sink.max_header_bytes = static_cast<uint64_t>(req.max_header_bytes);
        if (req.cancelled) sink.cancelled = &req.cancelled;
        sink.output = req.output;
        sink.body_sink = req.body_sink;
        if (req.event_stream) {
            sink.event_stream = &*req.event_stream;
            sink.stream_idle = req.timeout;
            sink.requested = Steady::now();
        }
        if (req.body_sink) req.body_sink->reset();
        if (req.output) reset_file(req.output);
        struct curl_slist* headers = nullptr;
        struct curl_slist* resolve = nullptr;
        std::string pin = u.hostname() + ":" + std::to_string(port) + ":" + join(addresses, ",");
        if (!addresses.empty()) resolve = curl_slist_append(resolve, pin.c_str());
#ifdef GHN_IMPERSONATE
        if (!req.declared_ua && curl_easy_impersonate(h, req.profile.c_str(), 1) != CURLE_OK) {
            curl_slist_free_all(resolve);
            throw FetchError("guard: this build cannot present itself as " + req.profile);
        }
#endif
        if (req.declared_ua) {
            headers = curl_slist_append(headers, ("User-Agent: " + declared_user_agent()).c_str());
        } else if (!req.user_agent.empty()) {
            headers = curl_slist_append(headers, ("User-Agent: " + req.user_agent).c_str());
        }
        if (!req.declared_ua && !impersonation_built()) {
            if (req.user_agent.empty()) headers = curl_slist_append(headers, ("User-Agent: " + browser_user_agent()).c_str());
            headers = curl_slist_append(headers, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
        }
        for (const auto& [k, v] : sent) headers = curl_slist_append(headers, (k + ": " + v).c_str());
        std::string cookie;
        const auto original = url_split(req.url);
        if (original.scheme == u.scheme && original.netloc == u.netloc)
            for (const auto& [k, v] : req.cookies) cookie += (cookie.empty() ? "" : "; ") + k + "=" + v;
        if (original.scheme == u.scheme && original.netloc == u.netloc)
            for (const auto& credential : req.credentials)
                if (std::any_of(credential.path_prefixes.begin(), credential.path_prefixes.end(),
                                [&](const auto& prefix) { return under_path(u.path, prefix); }))
                    headers = curl_slist_append(headers, (credential.name + ": " + credential.value).c_str());
        curl_easy_setopt(h, CURLOPT_URL, current.c_str());
        curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(h, CURLOPT_RESOLVE, resolve);
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
        curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
        if (req.body_sink) curl_easy_setopt(h, CURLOPT_HTTP_CONTENT_DECODING, 0L);
        curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(h, CURLOPT_PROXY, proxy.c_str());  // "" means none; none is inherited from the environment
        if (proxied) {
            curl_easy_setopt(h, CURLOPT_NOPROXY, "");
            if (!req.isolation.empty()) {
                curl_easy_setopt(h, CURLOPT_PROXYUSERNAME, req.isolation.c_str());
                curl_easy_setopt(h, CURLOPT_PROXYPASSWORD, proxy_password.c_str());
            }
        }
        curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout * 1000));
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::min({timeout, req.timeout, req.connect_timeout}) * 1000));
        if (req.event_stream || req.cancelled) {
            curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, transfer_progress);
            curl_easy_setopt(h, CURLOPT_XFERINFODATA, &sink);
        }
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
        if (sink.interrupted || (req.cancelled && req.cancelled())) throw FetchInterrupted();
        if (sink.max_header_bytes && sink.header_bytes > sink.max_header_bytes)
            throw FetchError("guard: the response headers are over " + std::to_string(sink.max_header_bytes) + " bytes");
        if (proxied && (rc == CURLE_COULDNT_RESOLVE_PROXY || rc == CURLE_COULDNT_CONNECT || rc == CURLE_PROXY))
            throw FetchError(std::string("tor: ") + curl_easy_strerror(rc));
        const bool stopped_stream = req.event_stream && status == 200 && (rc == CURLE_ABORTED_BY_CALLBACK || rc == CURLE_WRITE_ERROR || rc == CURLE_OPERATION_TIMEDOUT);
        if (rc != CURLE_OK && !stopped_stream && !(rc == CURLE_WRITE_ERROR && sink.truncated))
            throw FetchError(std::string("curl: ") + curl_easy_strerror(rc));
        if (req.output && std::fflush(req.output) != 0) throw FetchError("cannot flush acquisition file");
        const auto target = req.follow_redirects && redirect_status(static_cast<int>(status)) && !sink.headers["location"].empty()
                                ? url_join(current, sink.headers["location"]) : std::string();
        if (!target.empty() && (!req.follow_to || req.follow_to(target))) {
            hops.push_back(current);
            current = target;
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
        r.header_list = std::move(sink.header_list);
        r.body = std::move(sink.body);
        r.bytes = sink.bytes;
        r.truncated = sink.truncated;
        r.stream_complete = sink.stream_complete && !sink.truncated;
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
    if (!request.record || request.body_sink) return r;
    std::string digest = request.output ? sha256_file(request.output, r.bytes) : sha256_hex(r.body);
    std::lock_guard<std::mutex> g(mu_);
    if (request.output) create_exclusive(dir_ + "/bodies/" + digest, request.output, r.bytes);
    else create_exclusive(dir_ + "/bodies/" + digest, r.body);
    json::Value line = json::Value::object();
    line.set("url", request.url);
    line.set("final_url", r.final_url);
    line.set("status", r.status);
    json::Value h = json::Value::object();
    for (const auto& [k, v] : r.headers) h.set(k, v);
    line.set("headers", h);
    if (!r.header_list.empty()) {
        auto ordered = json::Value::array();
        for (const auto& [name, value] : r.header_list) {
            auto pair = json::Value::array();
            pair.push(name);
            pair.push(value);
            ordered.push(std::move(pair));
        }
        line.set("header_list", std::move(ordered));
    }
    line.set("body", digest);
    if (r.truncated) line.set("truncated", true);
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
        auto& entry = index_[v.str("url")];
        const auto* truncated = v.find("truncated");
        entry = {static_cast<int>(v.integer("status")), v.str("body"), {}, {}, truncated && truncated->as_bool()};
        if (const auto* start = v.find("stream_started"); start && start->is_number()) entry.stream_started = start->as_number();
        if (const auto* seconds = v.find("stream_seconds"); seconds && seconds->is_number()) entry.stream_seconds = seconds->as_number();
        if (const json::Value* hs = v.find("headers"))
            for (const auto& [k, x] : hs->members()) entry.headers[k] = x.as_string();
        if (const auto* ordered = v.find("header_list")) {
            for (const auto& header : ordered->as_array()) {
                const auto& pair = header.as_array();
                if (pair.size() != 2) throw FetchError("invalid ordered replay header");
                entry.header_list.emplace_back(pair[0].as_string(), pair[1].as_string());
            }
        }
    }
}

namespace {

class ReplayTextStream : public TextStream {
public:
    ReplayTextStream(const std::string& path, StreamRequest request)
        : file_(path, std::ios::binary), request_(std::move(request)) {
        if (!file_) throw FetchError("cannot read replay stream");
    }

    std::optional<std::string_view> next() override {
        if (request_.cancelled && request_.cancelled())
            return std::nullopt;
        message_.clear();
        for (int ch; (ch = file_.get()) != EOF;) {
            if (ch == '\n') return message_;
            if (message_.size() == request_.max_message_bytes) throw FetchError("stream message is too large");
            message_.push_back(static_cast<char>(ch));
        }
        if (file_.bad()) throw FetchError("replay stream I/O failed");
        if (message_.empty()) return std::nullopt;
        return message_;
    }

private:
    std::ifstream file_;
    StreamRequest request_;
    std::string message_;
};

}  // namespace

StreamOpen ReplayTransport::open_text_stream(const StreamRequest& request) {
    if ((request.cancelled && request.cancelled()) || (request.request_time && request.request_time() < 0.001)) return {};
    auto it = index_.find(request.url);
    // A cursor-free replay entry models one subscription over successive runs. The runner
    // still drops messages before its durable cursor.
    if (it == index_.end()) {
        if (const auto pos = request.url.rfind("&cursor="); pos != std::string::npos)
            it = index_.find(request.url.substr(0, pos));
    }
    if (it == index_.end()) return {404, {}, nullptr};
    const auto& entry = it->second;
    const auto retry = entry.headers.find("retry-after");
    StreamOpen out{entry.status, retry == entry.headers.end() ? "" : retry->second, nullptr};
    if (entry.status == 101 && !entry.truncated)
        out.connection = std::make_unique<ReplayTextStream>(dir_ + "/bodies/" + entry.body_file, request);
    return out;
}

Response ReplayTransport::get(const FetchRequest& request) {
    if (request.request_time && request.request_time() <= (request.event_stream ? request.event_stream->seconds : 0.0009))
        throw FetchError("guard: acquisition budget exhausted");
    Response r;
    r.url = request.url;
    r.final_url = request.url;
    if (request.output) reset_file(request.output);
    if (request.body_sink) request.body_sink->reset();
    auto it = index_.find(request.url);
    if (it == index_.end()) {
        r.status = 404;
        r.headers["content-type"] = "text/html";
        return r;
    }
    r.status = it->second.status;
    r.headers = it->second.headers;
    if (request.keep_header_list) r.header_list = it->second.header_list;
    const auto path = dir_ + "/bodies/" + it->second.body_file;
    File file(std::fopen(path.c_str(), "rb"), std::fclose);
    if (!file) throw FetchError("cannot read replay body");
    Sink sink;
    sink.max_bytes = static_cast<uint64_t>(std::max(0LL, request.max_bytes));
    sink.output = request.output;
    sink.body_sink = request.body_sink;
    sink.stream_ok = r.status == 200;
    if (request.event_stream) {
        sink.stream_ok = sink.stream_ok && request.body_sink && event_stream_type(r.headers) && it->second.stream_started > 0;
        if (sink.stream_ok) request.body_sink->begin(it->second.stream_started);
    }
    std::array<char, 65536> block;
    while (const auto n = std::fread(block.data(), 1, block.size(), file.get())) {
        if (request.event_stream && request.event_stream->cancelled && request.event_stream->cancelled()) {
            sink.truncated = true;
            break;
        }
        if (on_body(block.data(), 1, n, &sink) == n) continue;
        if (!sink.truncated) throw FetchError("cannot write replay body");
        break;
    }
    if (std::ferror(file.get()) || (request.output && std::fflush(request.output) != 0))
        throw FetchError("replay body I/O failed");
    r.body = std::move(sink.body);
    r.bytes = sink.bytes;
    r.truncated = sink.truncated || it->second.truncated;
    r.stream_complete = request.event_stream && sink.stream_ok && sink.bytes && !r.truncated &&
                        it->second.stream_seconds >= request.event_stream->seconds;
    return r;
}

}  // namespace ghn
