#include "gateway.hpp"

#include <arpa/inet.h>

#include "rx.hpp"
#include "url.hpp"

namespace ghn {

json::Value gateway_settings(const std::string& path) {
    auto file = toml_to_json(read_file(path));
    const auto* policy = file.find("challenges");
    if (!policy) strict::refuse("challenges", "missing [challenges] table");
    return *policy;
}

GatewayStatus::GatewayStatus(const json::Value& policy, ServiceWire& wire) : wire_(wire) {
    strict::Model m(policy,"challenges");
    const auto schema = m.literal("schema","",{"ghimera.challenges/1","ghimera.challenges/2"},true);
    provider_ = m.literal("provider","",{"byparr","flaresolverr"},true);
    version_ = m.str("provider_version","",true);
    if (!Regex(R"(\A[0-9]+[.][0-9]+[.][0-9]+(?:[-+][a-zA-Z0-9._-]+)?\z)").search(version_))
        strict::refuse("challenges.provider_version","pin a numeric release, for example 3.5.2");
    if (schema == "ghimera.challenges/1") {
        if (provider_ != "flaresolverr") strict::refuse("challenges.schema","Byparr needs /2 and an explicit wire dialect");
    } else {
        const auto dialect = m.literal("wire_dialect","",{"flaresolverr","byparr_seconds"},true);
        const bool seconds = provider_ == "byparr" && starts_with(version_,"2.");
        if (seconds != (dialect == "byparr_seconds"))
            strict::refuse("challenges.wire_dialect","byparr_seconds applies only to Byparr 2.x");
    }
    m.literal("network_boundary","",{"operator_managed_local_browser_gateway"},true);
    const auto endpoint = m.str("endpoint","",true);
    const auto url = url_split(endpoint);
    const auto host = url.hostname();
    const auto port = url.port();
    in_addr ip{};
    const bool loopback = host == "::1" ||
        (inet_pton(AF_INET,host.c_str(),&ip) == 1 && (ntohl(ip.s_addr) >> 24) == 127);
    const auto address = host == "::1" ? "[::1]" : host;
    local_.endpoint = "http://" + address + ":" + std::to_string(port) + "/";
    if (!loopback || port < 1 || port > 65535 || endpoint != local_.endpoint + "v1")
        strict::refuse("challenges.endpoint","use an exact numeric loopback HTTP /v1 endpoint with an explicit port");
    local_.allow_plaintext = true;
    local_.approved_addresses = {host};
    for (const auto& origin : m.strs("allowed_origins"))
        if (origin.empty() || public_http_origin(origin) != origin || ends_with(url_host(origin),".onion") ||
            !origins_.insert(origin).second)
            strict::refuse("challenges.allowed_origins","use unique canonical HTTP(S) origins on standard ports without Tor");
    if (origins_.empty()) strict::refuse("challenges.allowed_origins","name at least one authorized origin");
    std::set<std::string> cookies;
    for (const auto& name : m.strs("allowed_cookie_names"))
        if (!Regex(R"(\A[a-zA-Z0-9_-]+\z)").search(name) || !cookies.insert(name).second)
            strict::refuse("challenges.allowed_cookie_names","use distinct ASCII names");
    if (cookies.empty()) strict::refuse("challenges.allowed_cookie_names","required by the provider policy");
    const auto count = [&](const char* key, long long maximum) {
        if (!m.get(key)) strict::refuse(std::string("challenges.") + key,"required");
        return m.integer(key,0,1,maximum);
    };
    limit_ = int(count("max_attempts_per_run",10000));
    local_.max_request_bytes = count("max_request_bytes",32 << 20);
    local_.max_response_bytes = count("max_response_bytes",32 << 20);
    local_.max_header_bytes = count("max_header_bytes",1 << 20);
    count("max_cookie_bytes",32 << 20);
    count("session_cache_entries",1 << 20);
    if (!m.get("timeout_seconds") || !m.get("session_ttl_seconds"))
        strict::refuse("challenges","set timeout_seconds and session_ttl_seconds");
    local_.timeout_seconds = std::min(5.,m.flt("timeout_seconds",0,0,false));
    m.flt("session_ttl_seconds",0,0,false);
    m.finish();
    local_.check();
    digest_ = sha256_hex(json::dump(policy,{.sort_keys=true}));
}

bool GatewayStatus::covers(const std::string& url) const {
    return origins_.contains(public_http_origin(url));
}

json::Value GatewayStatus::describe() const {
    auto result = json::Value::object();
    result.set("schema","ghimera.gateway-status/1");
    result.set("provider",provider_);
    result.set("version",version_);
    result.set("policy_sha256",digest_);
    result.set("mode","status_only");
    result.set("automatic_recovery",false);
    result.set("recovery_runtime","python_collector");
    return result;
}

json::Value GatewayStatus::probe(std::atomic<int>& attempts, const std::function<bool()>& cancelled, double remaining) const {
    auto result = describe();
    auto finish = [&](const char* status) {
        result.set("status",status);
        return result;
    };
    if (remaining < 0 || (cancelled && cancelled())) return finish("cancelled");
    int used = attempts.load();
    do {
        if (used >= limit_) return finish("attempt_limit");
    } while (!attempts.compare_exchange_weak(used,used+1));
    result.set("attempt",used+1);
    ServiceRequest req;
    req.method = "GET";
    req.cancelled = cancelled;
    req.timeout_seconds = remaining > 0 ? std::min(remaining,local_.timeout_seconds) : local_.timeout_seconds;
    try {
        const auto response = wire_.send(local_,req);
        if (cancelled && cancelled()) return finish("cancelled");
        if (response.status != 200 || response.content_type() != "application/json" ||
            response.body.size() > size_t(local_.max_response_bytes)) return finish("unavailable");
        const auto body = json::parse(response.body);
        if (!body.is_object() || (body.has("msg") && body.has("message"))) return finish("invalid_status");
        std::set<std::string> keys;
        for (const auto& [key,_] : body.members()) if (!keys.insert(key).second) return finish("invalid_status");
        auto version = body.str("version");
        if (starts_with(version,"v")) version.erase(0,1);
        const auto message = ascii_lower(body.str("msg",body.str("message")));
        const auto ready = provider_ + " is ready";
        if (message != ready && message != ready + "!") return finish("unverified_provider");
        return finish(version == version_ ? "ready" : "version_mismatch");
    } catch (const std::exception&) {
        return finish(cancelled && cancelled() ? "cancelled" : "unavailable");
    }
}
}  // namespace ghn
