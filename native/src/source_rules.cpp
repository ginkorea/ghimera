#include "source_rules.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

#include "browser_records.hpp"
#include "credentials.hpp"
#include "fetch.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using json::Value;

namespace {

void need(bool holds, const std::string& where, const std::string& why) {
    if (!holds) strict::refuse(where, why);
}
bool numeric(const std::string& host) { return host.find(':') != std::string::npos || host.find_first_not_of("0123456789.") == std::string::npos; }

}  // namespace

Value read_transport(const Value& raw) {
    const auto out = record::read("TransportConfig", raw);
    static const Regex host(R"(\A[a-z0-9-]+(?:\.[a-z0-9-]+)+\z)"), proxy(R"(\Asocks5h://(?:127(?:\.[0-9]{1,3}){3}|\[::1\]):[0-9]{1,5}\z)");
    std::set<std::string> seen;
    bool tor = out.str("default_route") == "tor";
    for (const auto& rule : out.find("rules")->as_array()) {
        const auto name = rule.str("host");
        need(host.search(name).has_value() && seen.insert(name).second, "transport.rules", "names each exact lower-case host once, and not " + name);
        need(!ends_with(name, ".onion") || rule.str("route") == "tor", "transport.rules", name + " can only be read through Tor");
        tor |= rule.str("route") == "tor";
    }
    need(!tor || record::given(out, "tor"), "transport.tor", "is needed to read a site through Tor");
    if (!record::given(out, "tor")) return out;
    const auto& policy = *out.find("tor");
    need(proxy.search(policy.str("proxy_endpoint")).has_value(), "transport.tor.proxy_endpoint", "is socks5h://127.0.0.1:PORT, a Tor on this machine");
    need(policy.find("allow_open_web")->as_bool() || policy.find("allow_onion")->as_bool(), "transport.tor", "allows open web sites, onion sites or both");
    need(starts_with(policy.str("bridge_directory"), "/") && policy.str("bridge_directory").size() <= 70, "transport.tor.bridge_directory", "is an absolute path of at most 70 bytes");
    return out;
}

std::string transport_route(const Value& transport, const std::string& host) {
    if (ends_with(host, ".onion")) return "tor";
    for (const auto& rule : transport.find("rules")->as_array()) if (rule.str("host") == host) return rule.str("route");
    return transport.str("default_route");
}

std::vector<Value> read_sessions(const Value& raw) {
    need(raw.is_array(), "source_sessions", "is a list of tables");
    std::vector<Value> out;
    std::set<std::string> ids;
    for (const auto& one : raw.as_array()) {
        const auto policy = record::read("SourceSessionPolicy", one);
        const auto where = "source_sessions." + policy.str("session_id"), origin = policy.str("origin");
        const auto at = url_split(origin);
        static const Regex host(R"(\A[a-z0-9](?:[a-z0-9-]*[a-z0-9])?(?:\.[a-z0-9](?:[a-z0-9-]*[a-z0-9])?)+\z)"), header(R"(\A(?:authorization|cookie|x-[a-z0-9!#$%&'*+.^_`|~-]+)\z)");
        need(ids.insert(policy.str("session_id")).second, where, "stands there twice");
        need(!url_origin(origin).empty() && (at.path.empty() || at.path == "/") && !at.has_query && !at.has_fragment && host.search(split(at.netloc, ':')[0]).has_value() && !numeric(at.hostname()),
             where + ".origin", "is one site, like https://example.org");
        need(at.scheme == "https" || policy.find("allow_http")->as_bool(), where + ".allow_http", "is true for a session that goes over plain http");
        const auto prefixes = texts_of(*policy.find("path_prefixes")), names = texts_of(*policy.find("header_names"));
        for (const auto& path : prefixes)
            need(starts_with(path, "/") && path.find_first_of("?#%") == std::string::npos && browser::safe_path(public_http_origin(origin) + path) == path && std::count(prefixes.begin(), prefixes.end(), path) == 1,
                 where + ".path_prefixes", "holds plain paths that start with /, each once");
        for (const auto& name : names)
            need(header.search(name).has_value() && !starts_with(name, "x-forwarded-") && name != "x-real-ip" && std::count(names.begin(), names.end(), name) == 1, where + ".header_names", "holds authorization, cookie and x- headers, each once");
        for (const auto& other : out)
            for (const auto& theirs : texts_of(*other.find("path_prefixes")))
                need(url_origin(other.str("origin")) != url_origin(origin) || std::none_of(prefixes.begin(), prefixes.end(), [&](const auto& own) { return under_path(own, theirs) || under_path(theirs, own); }),
                     where + ".path_prefixes", "reaches the pages of " + other.str("session_id") + " too");
        out.push_back(policy);
    }
    return out;
}

void check_sessions_bound(const std::vector<Value>& sessions) {
    const auto& bound = bound_credentials().sources;
    std::set<std::string> known;
    for (const auto& policy : sessions) {
        const auto id = policy.str("session_id");
        known.insert(id);
        const auto held = bound.find(id);
        std::set<std::string> theirs;
        if (held != bound.end()) for (const auto& [name, _] : held->second) theirs.insert(name);
        const auto names = texts_of(*policy.find("header_names"));
        if (theirs != std::set(names.begin(), names.end())) throw std::invalid_argument("the credentials file does not hold the headers of the session " + id + ": " + join(names, ", "));
    }
    for (const auto& [id, _] : bound) if (!known.count(id)) throw std::invalid_argument("the credentials file names the session " + id + ", which the recipe does not have");
}

bool session_permits(const Value& policy, const std::string& url) {
    const auto path = url_split(url).path;  // one that is written in another way carries no session
    const auto prefixes = texts_of(*policy.find("path_prefixes"));
    return browser::safe_path(url) == (path.empty() ? "/" : path) && !url_origin(url).empty() && url_origin(url) == url_origin(policy.str("origin")) && std::any_of(prefixes.begin(), prefixes.end(), [&](const auto& one) { return under_path(path, one); });
}

Value session_use(const Value& policy, const std::string& url) {
    return fields({{"schema", "chimera.source-session-use/1"}, {"session_id", policy.str("session_id")}, {"request_url", url}, {"origin", policy.str("origin")}, {"header_names", *policy.find("header_names")},
                   {"policy_digest", record::digest(policy)}});
}

Value read_cadence(const Value& raw) {
    const auto out = record::read("CadenceConfig", raw);
    std::set<long long> seen;
    for (const auto& one : out.find("throttle_statuses")->as_array()) need(seen.insert(one.as_int()).second, "cadence.throttle_statuses", "holds each status once");
    need(out.find("throttle_base_seconds")->as_number() <= out.find("max_backoff_seconds")->as_number(), "cadence.throttle_base_seconds", "is at most max_backoff_seconds");
    return out;
}

}  // namespace ghn::ai
