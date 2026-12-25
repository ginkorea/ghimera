// Calls to servers the owner runs or has approved: search services now, model servers later.
// Apart from the page fetcher on purpose: no cookies, no browser fingerprint, no inherited proxy,
// no redirects, and only addresses the configuration allows. A credential is read from the
// environment for each call and never appears in an error, a receipt or a log.
#pragma once
#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "strict.hpp"

namespace ghn {

enum class ServiceReach {
    private_network,  // exact private or loopback addresses, each one approved
    gateway,          // one approved HTTPS origin, whose public addresses are each approved
    listed,           // any unicast address, each one approved
    open              // whatever public address the name has: a provider's own service
};

struct ServicePolicy {
    std::string endpoint;
    ServiceReach reach = ServiceReach::private_network;
    std::vector<std::string> approved_addresses;
    bool allow_plaintext = false, allow_plaintext_credentials = false;
    std::string gateway_origin;
    bool gateway_shared = false;  // 100.64.0.0/10 may be approved: a gateway's, or an overlay network's such as Tailscale
    std::string authorization = "none";       // none | bearer | api_key
    std::vector<std::string> credential_env;  // the first of these that is set
    std::string credential_header;            // send the bare value in this header instead
    std::string proxy;                        // socks5h, for an .onion service only
    std::string unix_socket;                  // reached through this path; the endpoint then only names the request
    double timeout_seconds = 60;
    long long max_request_bytes = 1 << 20, max_response_bytes = 8 << 20, max_header_bytes = 64 << 10;

    void check() const;  // throws std::invalid_argument
    bool credential_missing() const;
};

struct ServiceRequest {
    std::string method = "POST";  // POST | PUT | GET | HEAD | DELETE
    std::string query;            // already encoded
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    long long max_bytes = 0;     // 0 and 0: the policy's own limits; a call can only lower them
    double timeout_seconds = 0;
    std::function<bool()> cancelled;
};

struct ServiceResponse {
    int status = 0;
    std::string body;
    std::map<std::string, std::string> headers;  // lower-case names
    std::string content_type() const;
};

class ServiceError : public std::runtime_error {
public:
    ServiceError(const std::string& why, bool transient = false, int status = 0)
        : std::runtime_error(why), transient_(transient), status_(status) {}
    bool transient() const { return transient_; }
    int status() const { return status_; }

private:
    bool transient_;
    int status_;
};

class ServiceWire {
public:
    virtual ~ServiceWire() = default;
    virtual ServiceResponse send(const ServicePolicy& policy, const ServiceRequest& request) = 0;
};

class CurlServiceWire : public ServiceWire {
public:
    using Resolver = std::function<std::vector<std::string>(const std::string& host, int port)>;
    explicit CurlServiceWire(Resolver resolver = {});
    ServiceResponse send(const ServicePolicy& policy, const ServiceRequest& request) override;

private:
    Resolver resolver_;
};

// The connection settings of one service, as [search], [models.*] and the like write them.
// One that asks for a credential without credential_env takes the one --credentials binds to it.
ServicePolicy read_service(strict::Model& table, bool encoder = false);

struct RetryPolicy {
    double max_wait_seconds = 180, initial_backoff_seconds = 1, max_backoff_seconds = 30;
};
RetryPolicy read_retry(const json::Value& raw, const std::string& where);

bool transient_status(int status);
bool is_transient(const std::exception& failure);  // a ServiceError or AiCallError worth another try

// Runs `attempt`; a busy or dropped server is waited for, up to max_wait_seconds in all. Each try is a
// call of its own to whoever counts them, and any other failure is final.
template <class Attempt>
auto retry_transient(const RetryPolicy& policy, Attempt&& attempt, const std::function<void(double)>& sleep) {
    double waited = 0, delay = policy.initial_backoff_seconds;
    for (;;) {
        try {
            return attempt();
        } catch (const std::exception& e) {
            if (!is_transient(e) || waited + delay > policy.max_wait_seconds) throw;
        }
        sleep(delay);
        waited += delay;
        delay = std::min(delay * 2, policy.max_backoff_seconds);
    }
}

}  // namespace ghn
