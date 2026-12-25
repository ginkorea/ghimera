// The one HTTP GET: libcurl (HTTP/2), a real browser's TLS/HTTP2/header fingerprint when built
// with curl-impersonate (D2), public addresses only (resolved once, pinned for the request, so a
// DNS answer cannot change between the check and the connect), redirects hop by hop, bounded.
#pragma once
#include <cstdio>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ghn {

struct Response {
    std::string url, final_url;
    int status = 0;
    std::map<std::string, std::string> headers;  // lower-case names
    std::string body;
    double elapsed = 0;
    uint64_t bytes = 0;
    bool truncated = false;
    bool stream_complete = false;
    std::vector<std::string> hops;
    std::vector<std::pair<std::string, std::string>> header_list;
    std::vector<std::string> session;  // names of the session headers this page was asked with
    std::string browser_evidence;  // JSON, when a person's own browser gave this page in place of HTTP
    std::string header(const std::string& name) const {
        auto it = headers.find(name);
        return it == headers.end() ? "" : it->second;
    }
    std::string content_type() const;
};

bool redirect_status(int status);

struct EventStreamWindow {
    double seconds = 0;
    std::function<bool()> cancelled;
};

class ResponseBodySink {
public:
    virtual ~ResponseBodySink() = default;
    virtual void reset() = 0;
    virtual void begin(double) {}
    virtual bool write(std::string_view bytes) = 0;
    virtual std::optional<EventStreamWindow> window() const { return {}; }
};

class FetchError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class FetchInterrupted : public FetchError {
public:
    FetchInterrupted() : FetchError("acquisition interrupted") {}
};

// A header that carries a session. Sent only to the origin first asked, and only under its paths.
struct CredentialHeader {
    std::string name, value;
    std::vector<std::string> path_prefixes;
};

struct FetchRequest {
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<std::pair<std::string, std::string>> cookies;
    std::vector<CredentialHeader> credentials;
    std::string proxy;      // socks5h://127.0.0.1:PORT; names are then resolved by the proxy, never here
    std::string isolation;  // the proxy's user name, so each site gets its own Tor circuit
    double timeout = 40;
    long long max_bytes = 16LL * 1024 * 1024;
    int max_redirects = 5;
    std::string profile = "chrome145";   // impersonation profile
    std::string accept_language;
    std::function<double()> request_time;
    std::function<bool()> cancelled;
    std::function<bool(const std::string&)> allow_redirect;
    // Asked before each redirect: false hands the redirect back to the caller with its target uncontacted.
    std::function<bool(const std::string&)> follow_to;
    bool declared_ua = false;            // a decision may ask for a declared User-Agent
    std::string user_agent;              // the site's own choice of words; empty: the profile's
    long long max_header_bytes = 0;      // 0: libcurl's own limit
    double connect_timeout = 20;
    bool tor_check = false;              // through a proxy: look the name up there first, refuse a private address
    bool follow_redirects = true;
    bool record = true;
    bool keep_header_list = false;
    std::FILE* output = nullptr;  // write the capped body here and retain a small preview
    ResponseBodySink* body_sink = nullptr;  // stream HTTP 200 without retaining or recording its body
    std::optional<EventStreamWindow> event_stream;
};

struct StreamRequest {
    // HTTPS form of the public upgrade endpoint. Curl switches it to WSS.
    std::string url;
    double connect_seconds = 10, idle_seconds = 5, duration_seconds = 20;
    size_t max_message_bytes = 256 * 1024;
    std::function<double()> request_time;
    std::function<bool()> cancelled;
};

class TextStream {
public:
    virtual ~TextStream() = default;
    // The view is valid until the next read. EOF, timeout and cancellation end this connection.
    virtual std::optional<std::string_view> next() = 0;
};

struct StreamOpen {
    int status = 0;
    std::string retry_after;
    std::unique_ptr<TextStream> connection;
};

class Transport {
public:
    virtual ~Transport() = default;
    virtual Response get(const FetchRequest& request) = 0;
    virtual bool text_streams() const { return false; }
    virtual StreamOpen open_text_stream(const StreamRequest& request);
    // What the requests present: "chrome145" when impersonating, else "none".
    virtual std::string impersonation(const std::string& profile) const = 0;
};

class CurlTransport : public Transport {
public:
    CurlTransport();
    Response get(const FetchRequest& request) override;
    bool text_streams() const override;
    StreamOpen open_text_stream(const StreamRequest& request) override;
    std::string impersonation(const std::string& profile) const override;
    static bool impersonation_built();
    // Tests point the guard at a local server; production never sets it.
    void allow_private_for_tests(bool allow) { allow_private_ = allow; }
    // An owner's own test server, as 127.0.0.1:8080. Once one is declared, nothing else is contacted.
    void declare_test_server(const std::string& address);

private:
    std::vector<std::string> resolve(const std::string& host, int port) const;
    bool allow_private_ = false;
    std::vector<std::pair<std::string, int>> test_servers_;
};

// Records every response (index.jsonl + bodies by digest) while passing through to `inner`.
class RecordingTransport : public Transport {
public:
    RecordingTransport(Transport& inner, std::string dir);
    Response get(const FetchRequest& request) override;
    bool text_streams() const override { return inner_.text_streams(); }
    StreamOpen open_text_stream(const StreamRequest& request) override { return inner_.open_text_stream(request); }
    std::string impersonation(const std::string& profile) const override { return inner_.impersonation(profile); }

private:
    Transport& inner_;
    std::string dir_;
    std::mutex mu_;
};

// Answers from a recording, never the network (the last recorded answer per URL; unknown: 404).
// Used to measure the core on a small machine without collecting, and to replay a run exactly.
class ReplayTransport : public Transport {
public:
    explicit ReplayTransport(const std::string& dir);
    Response get(const FetchRequest& request) override;
    bool text_streams() const override { return true; }
    StreamOpen open_text_stream(const StreamRequest& request) override;
    std::string impersonation(const std::string& profile) const override { return profile; }
    size_t size() const { return index_.size(); }

private:
    struct Entry {
        int status;
        std::string body_file;
        std::map<std::string, std::string> headers;
        std::vector<std::pair<std::string, std::string>> header_list;
        bool truncated;
        double stream_started = 0, stream_seconds = 0;
    };
    std::string dir_;
    std::map<std::string, Entry> index_;
};

// The address guard (Python ipaddress.is_global): true when the address may be contacted.
bool is_public_address(const std::string& ip);
// Resolve and check; returns the addresses to pin, or throws FetchError("guard: ...").
std::vector<std::string> resolve_public(const std::string& host, int port, bool allow_private = false);

// Whether a request path is `prefix` or lies below it.
bool under_path(const std::string& path, const std::string& prefix);

// Whether curl-impersonate 2.3.2 knows this browser name.
bool impersonation_profile_known(const std::string& name);

// The declared User-Agent (a decision with ua = "declared").
std::string declared_user_agent();
std::string browser_user_agent();

}  // namespace ghn
