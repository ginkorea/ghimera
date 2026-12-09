// The one HTTP GET: libcurl (HTTP/2), a real browser's TLS/HTTP2/header fingerprint when built
// with curl-impersonate (D2), public addresses only (resolved once, pinned for the request, so a
// DNS answer cannot change between the check and the connect), redirects hop by hop, bounded.
#pragma once
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace ghn {

struct Response {
    std::string url, final_url;
    int status = 0;
    std::map<std::string, std::string> headers;  // lower-case names
    std::string body;
    double elapsed = 0;
    bool truncated = false;
    std::vector<std::string> hops;
    std::string header(const std::string& name) const {
        auto it = headers.find(name);
        return it == headers.end() ? "" : it->second;
    }
    std::string content_type() const;
};

class FetchError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct FetchRequest {
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<std::pair<std::string, std::string>> cookies;
    double timeout = 40;
    long long max_bytes = 16LL * 1024 * 1024;
    int max_redirects = 5;
    std::string profile = "chrome145";   // impersonation profile
    std::string accept_language;
    bool declared_ua = false;            // a decision may ask for a declared User-Agent
};

class Transport {
public:
    virtual ~Transport() = default;
    virtual Response get(const FetchRequest& request) = 0;
    // What the requests present: "chrome145" when impersonating, else "none".
    virtual std::string impersonation(const std::string& profile) const = 0;
};

class CurlTransport : public Transport {
public:
    CurlTransport();
    Response get(const FetchRequest& request) override;
    std::string impersonation(const std::string& profile) const override;
    static bool impersonation_built();
    // Tests point the guard at a local server; production never sets it.
    void allow_private_for_tests(bool allow) { allow_private_ = allow; }

private:
    bool allow_private_ = false;
};

// Records every response (index.jsonl + bodies by digest) while passing through to `inner`.
class RecordingTransport : public Transport {
public:
    RecordingTransport(Transport& inner, std::string dir);
    Response get(const FetchRequest& request) override;
    std::string impersonation(const std::string& profile) const override { return inner_.impersonation(profile); }

private:
    Transport& inner_;
    std::string dir_;
    std::mutex mu_;
};

// Answers from a recording, never the network (the last recorded answer per URL; unknown: 404).
// Used to measure the core on the Pi without collecting, and to replay a shadow exactly.
class ReplayTransport : public Transport {
public:
    explicit ReplayTransport(const std::string& dir);
    Response get(const FetchRequest& request) override;
    std::string impersonation(const std::string& profile) const override { return profile; }
    size_t size() const { return index_.size(); }

private:
    std::string dir_;
    std::map<std::string, std::pair<int, std::string>> index_;  // url -> (status, body file)
    std::map<std::string, std::map<std::string, std::string>> headers_;
};

// The address guard (Python ipaddress.is_global): true when the address may be contacted.
bool is_public_address(const std::string& ip);
// Resolve and check; returns the addresses to pin, or throws FetchError("guard: ...").
std::vector<std::string> resolve_public(const std::string& host, int port, bool allow_private = false);

// The declared User-Agent (a decision with ua = "declared").
std::string declared_user_agent();
std::string browser_user_agent();

}  // namespace ghn
