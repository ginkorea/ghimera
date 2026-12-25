#include "collect_scope.hpp"

#include <algorithm>
#include <stdexcept>

#include "record_json.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

void Scope::check() const {
    static const Regex name(R"(\A(?=.*[^0-9.])[a-z0-9-]*[a-z0-9][a-z0-9-]*(?:\.[a-z0-9-]*[a-z0-9][a-z0-9-]*)+\z)");
    if (allowed_hosts.empty()) throw std::invalid_argument("at least one host is allowed");
    for (const auto& host : allowed_hosts)
        if (!name.search(host)) throw std::invalid_argument("allowed hosts are exact names in lower case, like news.example.com, not " + host);
    if (content_types.empty()) throw std::invalid_argument("at least one content type is allowed");
    if (allowed_ports.empty() || std::any_of(allowed_ports.begin(), allowed_ports.end(), [](int port) { return port < 1 || port > 65535; }))
        throw std::invalid_argument("allowed ports are 1 to 65535");
    if (max_depth < 0) throw std::invalid_argument("max_depth is 0 or more");
}

bool Scope::permits(const std::string& url) const {
    if (std::any_of(url.begin(), url.end(), [](unsigned char c) { return c < 33; }) || !is_http_url(url)) return false;
    const auto parts = url_split(url);
    if (parts.netloc.find('@') != std::string::npos) return false;
    const auto host = url_host(url);
    if (std::find(allowed_hosts.begin(), allowed_hosts.end(), host) == allowed_hosts.end()) return false;
    long long port = parts.scheme == "https" ? 443 : 80;
    if (const auto colon = parts.netloc.rfind(':'); colon != std::string::npos && colon + 1 < parts.netloc.size()) {
        const auto digits = parts.netloc.substr(colon + 1);
        if (digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) return false;
        port = std::stoll(digits);
    }
    return std::find(allowed_ports.begin(), allowed_ports.end(), port) != allowed_ports.end();
}

json::Value Scope::json() const {
    json::Array ports(allowed_ports.begin(), allowed_ports.end());
    return fields({{"allowed_hosts", strings(allowed_hosts)}, {"max_depth", max_depth}, {"content_types", strings(content_types)}, {"allowed_ports", ports}});
}

Scope Scope::from(const json::Value& record) {
    Scope scope;
    for (const auto& host : record.find("allowed_hosts")->as_array()) scope.allowed_hosts.push_back(host.as_string());
    for (const auto& type : record.find("content_types")->as_array()) scope.content_types.push_back(type.as_string());
    scope.allowed_ports.clear();
    for (const auto& port : record.find("allowed_ports")->as_array()) scope.allowed_ports.push_back(static_cast<int>(port.as_int()));
    scope.max_depth = record.integer("max_depth");
    return scope;
}

}  // namespace ghn::ai
