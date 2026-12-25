#include "service.hpp"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <netdb.h>

#include <algorithm>
#include <memory>

#include "ai.hpp"
#include "api.hpp"
#include "credentials.hpp"
#include "fetch.hpp"
#include "rx.hpp"
#include "url.hpp"

namespace ghn {

namespace {

[[noreturn]] void invalid(const std::string& why) { throw std::invalid_argument(why); }

// The address as bytes, or empty when `text` is not one in its canonical spelling.
std::string address_bytes(const std::string& text) {
    unsigned char bytes[16];
    char canonical[INET6_ADDRSTRLEN];
    for (const auto& [family, size] : {std::pair{AF_INET, 4}, std::pair{AF_INET6, 16}})
        if (inet_pton(family, text.c_str(), bytes) == 1 && inet_ntop(family, bytes, canonical, sizeof canonical) && text == canonical)
            return std::string(reinterpret_cast<char*>(bytes), static_cast<size_t>(size));
    return {};
}

bool shared_address(const std::string& b) {
    return b.size() == 4 && static_cast<unsigned char>(b[0]) == 100 && (b[1] & 0xC0) == 64;
}

bool private_address(const std::string& b) {
    const auto at = [&](size_t i) { return static_cast<unsigned char>(b[i]); };
    if (b.size() == 4)
        return at(0) == 10 || at(0) == 127 || (at(0) == 172 && (at(1) & 0xF0) == 16) || (at(0) == 192 && at(1) == 168);
    return b == std::string(15, '\0') + '\x01' || (at(0) & 0xFE) == 0xFC;
}

bool public_unicast(const std::string& text, const std::string& b) {
    // A cloud's own metadata addresses, and IPv6 forms that carry another address inside.
    if (text == "168.63.129.16" || text == "100.100.100.200" || !is_public_address(text)) return false;
    const auto begins = [&](std::string_view prefix) { return std::string_view(b).starts_with(prefix); };
    using namespace std::string_view_literals;
    return b.size() == 4 || !(begins("\0\0\0\0\0\0\0\0\0\0\xff\xff"sv) || begins("\x20\x02"sv) || begins("\x20\x01\0\0"sv) ||
                              begins("\0\x64\xff\x9b\0\0\0\0\0\0\0\0"sv) || begins("\0\x64\xff\x9b\0\x01"sv));
}

std::string https_origin(const std::string& endpoint) {
    static const Regex host_name(R"(\A[a-z0-9](?:[a-z0-9-]*[a-z0-9])?(?:\.[a-z0-9](?:[a-z0-9-]*[a-z0-9])?)*\z)");
    const auto url = url_split(endpoint);
    const auto host = url.hostname();
    auto authority = host.find(':') == std::string::npos ? host : "[" + host + "]";
    if (const auto port = url.port(); port > 0 && port != 443) authority += ":" + std::to_string(port);
    if (url.scheme != "https" || url.netloc != authority || !starts_with(endpoint, "https://" + authority) ||
        (address_bytes(host).empty() && !host_name.search(host)))
        invalid("a gateway is one HTTPS origin in its plain spelling, like https://models.example.org");
    return "https://" + authority;
}

std::vector<std::string> system_addresses(const std::string& host, int port) {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found) != 0) return {};
    std::vector<std::string> out;
    for (auto* one = found; one; one = one->ai_next) {
        char text[INET6_ADDRSTRLEN];
        const void* raw = one->ai_family == AF_INET ? static_cast<const void*>(&reinterpret_cast<sockaddr_in*>(one->ai_addr)->sin_addr)
                                                    : &reinterpret_cast<sockaddr_in6*>(one->ai_addr)->sin6_addr;
        if (inet_ntop(one->ai_family, raw, text, sizeof text) && std::find(out.begin(), out.end(), text) == out.end())
            out.emplace_back(text);
    }
    freeaddrinfo(found);
    return out;
}

struct Bounded {
    std::string body;
    std::map<std::string, std::string> headers;
    size_t max_body = 0, max_headers = 0, header_bytes = 0;
    bool exhausted = false;
    const std::function<bool()>* cancelled = nullptr;
};

size_t take_body(char* data, size_t size, size_t n, void* user) {
    auto& got = *static_cast<Bounded*>(user);
    if (size * n > got.max_body - got.body.size()) { got.exhausted = true; return 0; }
    got.body.append(data, size * n);
    return size * n;
}

size_t take_header(char* data, size_t size, size_t n, void* user) {
    auto& got = *static_cast<Bounded*>(user);
    if ((got.header_bytes += size * n) > got.max_headers) { got.exhausted = true; return 0; }
    const std::string line(data, size * n);
    if (starts_with(line, "HTTP/")) got.headers.clear();
    else if (const auto colon = line.find(':'); colon != std::string::npos)
        got.headers[ascii_lower(py_strip(line.substr(0, colon)))] = py_strip(line.substr(colon + 1));
    return size * n;
}

int stop_when_cancelled(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto& cancelled = *static_cast<Bounded*>(user)->cancelled;
    return cancelled && cancelled();
}

std::string credential(const ServicePolicy& policy) {
    for (const auto& name : policy.credential_env)
        if (auto secret = read_api_secret(name); secret && secret->find(' ') == std::string::npos) return *secret;
    return {};
}

}  // namespace

std::string ServiceResponse::content_type() const {
    const auto found = headers.find("content-type");
    return found == headers.end() ? "" : ascii_lower(py_strip(split(found->second, ';')[0]));
}

void ServicePolicy::check() const {
    const auto url = url_split(endpoint);
    const auto host = url.hostname();
    if ((url.scheme != "http" && url.scheme != "https") || host.empty() || url.netloc.find('@') != std::string::npos ||
        url.has_query || url.has_fragment || url.port() == 0 || url.port() > 65535 ||
        std::any_of(endpoint.begin(), endpoint.end(), [](unsigned char c) { return c <= ' ' || c >= 127 || c == '\\'; }))
        invalid("the endpoint is one http(s) address without a user name, a query or a fragment");
    const bool plain = url.scheme == "http", onion = ends_with(host, ".onion");
    if (onion ? reach != ServiceReach::open || proxy.empty() : !proxy.empty()) invalid("an .onion service is reached through Tor, and only it");
    if (plain && !onion && !allow_plaintext && reach != ServiceReach::open) invalid("an http endpoint needs allow_plaintext = true");
    if ((authorization == "none") != credential_env.empty()) invalid("authorization and credential_env go together");
    if (plain && !onion && authorization != "none" && !allow_plaintext_credentials)
        invalid("sending a credential over http needs allow_plaintext_credentials = true");
    if (timeout_seconds <= 0 || max_request_bytes <= 0 || max_response_bytes <= 0 || max_header_bytes <= 0) invalid("limits are above zero");
    if (reach == ServiceReach::open) {
        if (!approved_addresses.empty()) invalid("approved_addresses do not apply here");
        return;
    }
    if (approved_addresses.empty()) invalid("approved_addresses lists each address the service may have");
    if (reach == ServiceReach::gateway &&
        (https_origin(gateway_origin) != gateway_origin || https_origin(endpoint) != gateway_origin || allow_plaintext || allow_plaintext_credentials))
        invalid("the endpoint lies on the approved gateway origin, over HTTPS");
    for (const auto& address : approved_addresses) {
        const auto bytes = address_bytes(address);
        if (bytes.empty()) invalid("approved address '" + address + "' is not an address in its usual spelling");
        if (std::count(approved_addresses.begin(), approved_addresses.end(), address) > 1) invalid("approved address " + address + " repeats");
        const bool open = public_unicast(address, bytes) || (shared_address(bytes) && address != "100.100.100.200" &&
                                                             (gateway_shared || reach == ServiceReach::listed));
        if (reach == ServiceReach::private_network ? !(private_address(bytes) || (gateway_shared && shared_address(bytes) && address != "100.100.100.200"))
                                                   : !(open || (reach == ServiceReach::listed && private_address(bytes))))
            invalid("approved address " + address + (reach == ServiceReach::private_network ? " is not private" : " may not be used"));
    }
    if (!address_bytes(host).empty() && std::find(approved_addresses.begin(), approved_addresses.end(), host) == approved_addresses.end())
        invalid("the endpoint's address is not among approved_addresses");
}

bool ServicePolicy::credential_missing() const { return authorization != "none" && credential(*this).empty(); }

CurlServiceWire::CurlServiceWire(Resolver resolver) : resolver_(resolver ? std::move(resolver) : system_addresses) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

ServiceResponse CurlServiceWire::send(const ServicePolicy& policy, const ServiceRequest& request) {
    policy.check();
    const bool sends_body = request.method == "POST" || request.method == "PUT";
    if ((!sends_body && ((request.method != "GET" && request.method != "HEAD" && request.method != "DELETE") || !request.body.empty())) ||
        request.max_bytes < 0 || request.timeout_seconds < 0)
        invalid("unsupported service request");
    if (static_cast<long long>(request.body.size()) > policy.max_request_bytes) throw ServiceError("the request is over max_request_bytes");
    const auto url = url_split(policy.endpoint);
    const auto host = url.hostname();
    const int port = url.port() > 0 ? url.port() : url.scheme == "https" ? 443 : 80;
    const auto address = policy.endpoint + (request.query.empty() ? "" : "?" + request.query);

    using List = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;
    List resolve(nullptr, curl_slist_free_all), headers(nullptr, curl_slist_free_all);
    const auto append = [](List& list, const std::string& line) {
        auto* grown = curl_slist_append(list.get(), line.c_str());
        if (!grown) throw std::bad_alloc();
        list.release();
        list.reset(grown);
    };
    if (policy.proxy.empty()) {
        const bool named = address_bytes(host).empty();
        const auto addresses = named ? resolver_(host, port) : std::vector<std::string>{host};
        if (addresses.empty()) throw ServiceError("the service's name has no address", true);
        for (const auto& one : addresses)
            if (policy.reach == ServiceReach::open ? !is_public_address(one)
                                                   : std::find(policy.approved_addresses.begin(), policy.approved_addresses.end(), one) == policy.approved_addresses.end())
                throw ServiceError("the service's name leads to an address that is not approved");
        if (named) append(resolve, host + ":" + std::to_string(port) + ":" + join(addresses, ","));
    }
    if (std::none_of(request.headers.begin(), request.headers.end(), [](const auto& header) { return header.first == "Accept"; }))
        append(headers, "Accept: application/json");
    if (sends_body) append(headers, "Content-Type: application/json");
    append(headers, "Expect:");
    for (const auto& [name, value] : request.headers) append(headers, name + ": " + value);
    if (policy.authorization != "none") {
        const auto secret = credential(policy);
        if (secret.empty()) throw ServiceError("no credential in $" + join(policy.credential_env, " or $"));
        append(headers, !policy.credential_header.empty() ? policy.credential_header + ": " + secret :
                        (policy.authorization == "api_key" ? "Authorization: ApiKey " : "Authorization: Bearer ") + secret);
    }

    Bounded got;
    got.max_body = static_cast<size_t>(request.max_bytes ? std::min(request.max_bytes, policy.max_response_bytes) : policy.max_response_bytes);
    got.max_headers = static_cast<size_t>(policy.max_header_bytes);
    got.cancelled = &request.cancelled;
    const double seconds = request.timeout_seconds > 0 ? std::min(request.timeout_seconds, policy.timeout_seconds) : policy.timeout_seconds;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    if (!handle) throw ServiceError("cannot start a service call");
    CURL* h = handle.get();
    curl_easy_setopt(h, CURLOPT_URL, address.c_str());
    curl_easy_setopt(h, CURLOPT_RESOLVE, resolve.get());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(h, CURLOPT_USERAGENT, "ghimera-native");
    curl_easy_setopt(h, CURLOPT_PROXY, policy.proxy.c_str());  // "" means none, whatever the environment says
    curl_easy_setopt(h, CURLOPT_NOPROXY, "");
    if (!policy.unix_socket.empty()) curl_easy_setopt(h, CURLOPT_UNIX_SOCKET_PATH, policy.unix_socket.c_str());
    curl_easy_setopt(h, CURLOPT_NETRC, static_cast<long>(CURL_NETRC_IGNORED));
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, policy.reach == ServiceReach::gateway ? "https" : "http,https");
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, std::max(1L, static_cast<long>(seconds * 1000)));
    if (sends_body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, request.body.c_str());
        if (request.method == "PUT") curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, "PUT");
    } else if (request.method == "HEAD") {
        curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
    } else if (request.method == "DELETE") {
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, "DELETE");
    }
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, take_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &got);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, take_header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &got);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, stop_when_cancelled);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, &got);
    const auto result = curl_easy_perform(h);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    if (got.exhausted) throw ServiceError("the answer is over the size limit", false, static_cast<int>(status));
    if (result == CURLE_ABORTED_BY_CALLBACK) throw ServiceError("the call was cancelled");
    if (result != CURLE_OK)
        throw ServiceError(std::string("the service did not answer: ") + curl_easy_strerror(result), result != CURLE_PEER_FAILED_VERIFICATION);
    if (policy.reach == ServiceReach::gateway && redirect_status(static_cast<int>(status)))
        throw ServiceError("the gateway redirected, which is refused", false, static_cast<int>(status));
    return {static_cast<int>(status), std::move(got.body), std::move(got.headers)};
}

ServicePolicy read_service(strict::Model& m, bool encoder) {
    using strict::refuse;
    ServicePolicy policy;
    policy.endpoint = m.str("endpoint", "", true);
    if (!m.get("approved_addresses")) refuse(m.where() + ".approved_addresses", "is required");
    policy.approved_addresses = m.strs("approved_addresses");
    policy.allow_plaintext = m.boolean("allow_plaintext", false);
    policy.allow_plaintext_credentials = m.boolean("allow_plaintext_credentials", false);
    policy.authorization = m.literal("authorization", "none", {"none", "bearer", "api_key"});
    policy.timeout_seconds = m.flt("timeout_seconds", policy.timeout_seconds, 0, false, 3600);
    policy.max_request_bytes = m.integer("max_request_bytes", policy.max_request_bytes, 1);
    policy.max_response_bytes = m.integer("max_response_bytes", policy.max_response_bytes, 1);
    policy.max_header_bytes = m.integer("max_header_bytes", policy.max_header_bytes, 1);
    if (m.get("credential_env")) policy.credential_env = {m.str("credential_env", "")};
    if (const auto* raw = m.get("gateway")) {
        strict::Model gateway(*raw, m.where() + ".gateway");
        gateway.literal("schema", "", {"ghimera.self-hosted-gateway/1"}, true);
        policy.reach = ServiceReach::gateway;
        policy.gateway_origin = gateway.str("origin", "", true);
        if (gateway.get("address_scope"))
            policy.gateway_shared = gateway.literal("address_scope", "global", {"global", "global_or_shared"}) == "global_or_shared";
        gateway.finish();
        m.put("gateway", gateway.out());
    }
    static const Regex env_name(R"(\A[A-Z_][A-Z0-9_]{0,127}\z)");
    for (const auto& name : policy.credential_env)
        if (!env_name.search(name)) refuse(m.where() + ".credential_env", "names the environment variable that holds the value, never the value");
    if (policy.authorization != "none" && policy.credential_env.empty())
        if (const auto name = bound_credentials().variable(policy.endpoint, encoder); !name.empty()) policy.credential_env = {name};
    try { policy.check(); } catch (const std::exception& e) { refuse(m.where(), e.what()); }
    return policy;
}

RetryPolicy read_retry(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    RetryPolicy retry;
    m.literal("schema", "ghimera.model-retry/1", {"ghimera.model-retry/1"});
    retry.max_wait_seconds = m.flt("max_wait_seconds", retry.max_wait_seconds, 0, true);
    retry.initial_backoff_seconds = m.flt("initial_backoff_seconds", retry.initial_backoff_seconds, 0, false);
    retry.max_backoff_seconds = m.flt("max_backoff_seconds", retry.max_backoff_seconds, 0, false);
    m.finish();
    if (retry.initial_backoff_seconds > retry.max_backoff_seconds) strict::refuse(where, "initial_backoff_seconds is above max_backoff_seconds");
    return retry;
}

bool transient_status(int status) {
    return status == 408 || status == 409 || status == 425 || status == 429 || status == 500 || (status >= 502 && status <= 504);
}

bool is_transient(const std::exception& failure) {
    if (const auto* call = dynamic_cast<const AiCallError*>(&failure)) return call->transient;
    const auto* service = dynamic_cast<const ServiceError*>(&failure);
    return service && service->transient();
}

}  // namespace ghn
