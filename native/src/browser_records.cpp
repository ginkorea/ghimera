#include "browser_records.hpp"

#include <arpa/inet.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <tuple>

#include "fetch.hpp"
#include "record_shapes.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::browser {

using json::Value;
using record::given;
using record::refuse;

namespace {

void need(bool held, const char* otherwise) {
    if (!held) refuse(otherwise);
}

using Origin = std::tuple<std::string, std::string, int>;

std::optional<Origin> origin_of(const std::string& url) {
    const auto parts = url_split(url);
    if ((parts.scheme != "http" && parts.scheme != "https") || parts.hostname().empty() || parts.netloc.find('@') != std::string::npos ||
        std::any_of(url.begin(), url.end(), [](unsigned char c) { return c < 33; })) return std::nullopt;
    static const Regex port(R"(:([0-9]{1,5})\z)");
    const auto named = port.search(parts.netloc);
    if (!named && parts.netloc.back() != ']' && parts.netloc.rfind(':') != std::string::npos && parts.netloc.back() != ':') return std::nullopt;
    const int number = named ? std::stoi(named->group(1)) : parts.scheme == "https" ? 443 : 80;
    if (number < 1 || number > 65535) return std::nullopt;
    return Origin{parts.scheme, parts.hostname(), number};
}

bool exact(const std::string& url) { return origin_of(url) && safe_path(url); }

bool loopback(const std::string& host) {
    unsigned char bytes[16];
    if (::inet_pton(AF_INET, host.c_str(), bytes) == 1) return bytes[0] == 127;
    in6_addr six;
    return ::inet_pton(AF_INET6, host.c_str(), &six) == 1 && IN6_IS_ADDR_LOOPBACK(&six);
}

// The names in a zip file's directory; nothing is unpacked.
std::set<std::string> zip_members(const std::string& body) {
    const auto number = [&](size_t at, int bytes) {
        size_t value = 0;
        for (int i = bytes; i--;) value = value << 8 | static_cast<unsigned char>(body[at + static_cast<size_t>(i)]);
        return value;
    };
    std::set<std::string> names;
    const auto end = body.rfind("PK\x05\x06");
    if (end == std::string::npos || end + 22 > body.size()) return names;
    size_t at = number(end + 16, 4);
    for (size_t left = number(end + 10, 2); left; --left) {
        if (at + 46 > end || body.compare(at, 4, "PK\x01\x02") != 0) return {};
        const auto length = number(at + 28, 2);
        if (at + 46 + length > end) return {};
        names.insert(body.substr(at + 46, length));
        at += 46 + length + number(at + 30, 2) + number(at + 32, 2);
    }
    return names;
}

template <class List>
bool distinct(const List& list) { return std::set<typename List::value_type>(list.begin(), list.end()).size() == list.size(); }

std::vector<std::string> texts(const Value& record, const char* key) {
    std::vector<std::string> out;
    if (const auto* list = record.find(key)) for (const auto& one : list->as_array()) out.push_back(one.as_string());
    return out;
}
bool names(const Value& record, const char* key, const std::string& value) {
    const auto held = texts(record, key);
    return std::find(held.begin(), held.end(), value) != held.end();
}

const json::Array& list(const Value& record, const char* key) {
    static const json::Array none;
    const auto* held = record.find(key);
    return held && held->is_array() ? held->as_array() : none;
}

const Value* action_for(const Value& holder, const char* key, const std::string& url) {
    for (const auto& one : list(holder, key)) if (one.str("source_url") == url) return &one;
    return nullptr;
}

const Value* table(const Value& record, const char* key) {
    const auto* held = record.find(key);
    return held && held->is_object() ? held : nullptr;
}

long long spent(const Value& evidence) {
    long long total = 0;
    for (const auto& one : list(evidence, "assistance")) total += one.find("request")->integer("observed_dom_bytes");
    return total;
}

long long probe_size(const Value& evidence) {
    const auto* tor = table(evidence, "tor");
    return tor ? static_cast<long long>(tor->str("probe_body").size()) : 0;
}

bool same_policy(const Value& evidence, const Value& policy) {
    return evidence.str("policy_digest") == record::digest(policy) && evidence.str("session_id") == policy.str("session_id") &&
           evidence.str("target_id") == policy.str("target_id");
}

void check_chain(const Value& chain) {
    const auto& hops = list(chain, "hops");
    std::set<std::string> urls, ids;
    for (size_t i = 0; i < hops.size(); ++i) {
        const auto& hop = hops[i];
        need(exact(hop.str("url")), "a move of the browser names no exact page");
        need(urls.insert(hop.str("url")).second && ids.insert(hop.str("request_id")).second, "the browser's moves repeat");
        if (i) need(hop.str("redirected_from") == hops[i - 1].str("request_id") && hop.str("frame_id") == hops[0].str("frame_id") &&
                        hop.str("network_id") == hops[0].str("network_id"), "a redirect belongs to another chain");
    }
    need(!hops.empty() && !given(hops.front(), "redirected_from") && hops.front().str("url") == chain.str("request_url") &&
             hops.back().str("url") == chain.str("final_url"), "the browser's moves do not lead from the asked page to the read one");
}

void check_navigation(const Value* chain, const Value& policy, const std::string& asked, const std::string& final_url) {
    const auto* rules = table(policy, "navigation");
    if (!chain) return need(!rules, "a checked browser's page needs the record of its moves");
    need(rules, "a record of moves needs the settings that checked them");
    check_chain(*chain);
    const auto& hops = list(*chain, "hops");
    need(chain->str("policy_digest") == record::digest(*rules) && chain->str("browser_policy_digest") == record::digest(policy) &&
             chain->str("target_id") == policy.str("target_id") && static_cast<long long>(hops.size()) - 1 <= rules->integer("max_redirects") &&
             std::all_of(hops.begin(), hops.end(), [&](const auto& hop) { return permits(policy, hop.str("url")); }),
         "the browser's moves do not fit the settings");
    need(chain->str("request_url") == asked && chain->str("final_url") == final_url, "the browser's moves belong to another page");
}

void check_route(const Value& evidence, const Value& policy) {
    const auto* tor = table(evidence, "tor");
    const auto how = evidence.str("route_verification");
    if (evidence.str("declared_route") == "direct") return need(!tor && how == "operator_declaration_only", "a direct page cannot claim a proof of Tor");
    const auto* rules = table(policy, "tor_verification");
    need(tor && rules && how == "native_proxy_and_tor_probe" && *tor->find("policy") == *rules && tor->str("target_id") == policy.str("target_id") &&
             table(policy, "navigation"), "a page through Tor needs the proof its settings ask for");
    check_tor_proof(*tor);
    check_navigation(table(*tor, "navigation"), policy, rules->str("probe_url"), rules->str("probe_url"));
}

// The requests a person resumed, in order, all for this one capture.
void check_helped(const Value& evidence, const Value& policy) {
    long long attempt = 0;
    for (const auto& one : list(evidence, "assistance")) {
        const auto& request = *one.find("request");
        need(one.str("action") == "resume" && request.integer("attempt") == ++attempt && request.str("capture_id") == evidence.str("capture_id") &&
                 request.str("request_url") == evidence.str("request_url"), "a person's help belongs to another capture");
        check_assistance(request, policy);
    }
    need(attempt <= policy.integer("max_assistance_attempts"), "more help was asked than the settings allow");
}

void check_dom(const Value& evidence, const Value& policy) {
    const auto* turned = table(evidence, "pagination");
    const auto* action = action_for(policy, "pagination", evidence.str("request_url"));
    long long landing = 0;
    if (turned) {
        const auto page = turned->str("landing_dom");
        landing = static_cast<long long>(page.size());
        need(landing && sha256_hex(page) == turned->str("landing_dom_sha256") && utf8_sanitize(page) == page, "the page a click was made on does not match its digest");
    }
    need(evidence.integer("collector_dom_bytes_read") == evidence.integer("dom_bytes") + landing + probe_size(evidence) + spent(evidence),
         "the bytes read do not add up");
    need(evidence.integer("dom_bytes") <= policy.integer("max_dom_bytes"), "the page is over max_dom_bytes");
    need(static_cast<bool>(turned) == static_cast<bool>(action), "a page reached by a click needs the click its settings name");
    if (!turned) return;
    need(*turned->find("action") == *action && landing <= policy.integer("max_dom_bytes"), "the click is not the one its settings name");
    const auto* chain = table(*turned, "landing_navigation");
    check_navigation(chain, policy, action->str("navigation_url"), chain->str("final_url"));
}

void check_download(const Value& evidence, const Value& policy) {
    const auto* rules = table(policy, "downloads");
    need(rules, "a download needs the settings that allow it");
    const auto type = evidence.str("content_type"), asked = evidence.str("request_url");
    const auto* action = action_for(*rules, "actions", asked);
    const auto* chain = table(evidence, "navigation");
    const auto* landing = table(evidence, "landing_navigation");
    const bool clicked = action && given(*action, "selector");
    need(action ? action->str("content_type") == type : names(*rules, "navigation_content_types", type), "the settings do not allow this format");
    need(evidence.integer("collector_file_bytes_read") == evidence.integer("file_bytes") && spent(evidence) <= evidence.integer("collector_dom_bytes_read") &&
             (type == "application/pdf") == (evidence.str("media_observation") == "pdf_header_at_start"), "the file's record contradicts itself");
    need(evidence.str("download_adapter_revision") == rules->str("adapter_revision") &&
             evidence.str("navigation_url") == (action ? action->str("navigation_url") : asked) && (chain || evidence.str("final_url") == asked) &&
             clicked == given(evidence, "initiator_url") && (!clicked || permits(policy, evidence.str("initiator_url"))) &&
             evidence.integer("file_bytes") <= rules->integer("max_file_bytes") &&
             evidence.integer("collector_dom_bytes_read") <=
                 policy.integer("max_dom_bytes") * (policy.integer("max_assistance_attempts") + 1) + probe_size(evidence),
         "the download does not fit its settings");
    if (clicked) check_navigation(landing, policy, action->str("navigation_url"), evidence.str("initiator_url"));
    else need(!landing, "a file asked for by its address was not clicked");
}

void check_shown(const Value& evidence, const Value& policy) {
    const auto* rules = table(policy, "downloads");
    const auto* shown = rules ? table(*rules, "inline") : nullptr;
    need(shown, "a document shown in the page needs the settings that allow it");
    const auto type = evidence.str("content_type");
    need((table(evidence, "navigation") || evidence.str("request_url") == evidence.str("final_url")) && evidence.str("document_url") == evidence.str("final_url") &&
             evidence.integer("collector_file_bytes_read") == evidence.integer("file_bytes") &&
             (type == "application/pdf") == (evidence.str("media_observation") == "pdf_header_at_start") &&
             essence(evidence.str("navigation_content_type")) == type && essence(evidence.str("response_content_type")) == type,
         "the shown document's record contradicts itself");
    need(evidence.str("response_adapter_revision") == shown->str("adapter_revision") && names(*shown, "content_types", type) &&
             evidence.integer("file_bytes") <= rules->integer("max_file_bytes"), "the shown document does not fit its settings");
}

}  // namespace

std::optional<std::string> safe_path(const std::string& url) {
    auto path = url_split(url).path;
    if (path.empty()) path = "/";
    const auto lowered = ascii_lower(path);
    if (lowered.find("%2f") != std::string::npos || lowered.find("%5c") != std::string::npos) return std::nullopt;
    std::string out;
    for (size_t i = 0; i < path.size(); ++i) {
        const auto digit = [&](size_t at) { return at < path.size() ? std::string("0123456789abcdef").find(lowered[at]) : std::string::npos; };
        if (path[i] == '%' && digit(i + 1) != std::string::npos && digit(i + 2) != std::string::npos) {
            out += static_cast<char>(digit(i + 1) * 16 + digit(i + 2));
            i += 2;
        } else out += path[i];
    }
    if (out.find_first_of("%\\") != std::string::npos || utf8_sanitize(out) != out ||
        std::any_of(out.begin(), out.end(), [](unsigned char c) { return c < 32 || c == 127; })) return std::nullopt;
    for (const auto& part : split(out, '/')) if (part == "." || part == "..") return std::nullopt;
    return out;
}

bool is_barrier(const std::string& refusal) { return refusal == "challenge_not_solved" || refusal == "login_wall" || refusal == "paywall"; }

std::string essence(const std::string& content_type) { return ascii_lower(py_strip(split(content_type, ';')[0])); }

std::string media_seen(const std::string& body, const std::string& type) {
    if (type == "application/pdf") return starts_with(body, "%PDF-") ? "pdf_header_at_start" : "";
    if (type != kDocx || !starts_with(body, "PK\x03\x04")) return "";
    const auto members = zip_members(body);
    return members.contains("[Content_Types].xml") && members.contains("word/document.xml") ? "docx_archive_members" : "";
}

bool permits(const Value& human, const std::string& url) {
    const auto origin = origin_of(url);
    const auto path = safe_path(url);
    if (!origin || !path) return false;
    return std::any_of(list(human, "origins").begin(), list(human, "origins").end(), [&](const auto& one) {
        const auto prefixes = texts(one, "path_prefixes");
        return origin_of(one.str("origin")) == origin && std::any_of(prefixes.begin(), prefixes.end(), [&](const auto& prefix) {
            return *path == prefix || starts_with(*path, ends_with(prefix, "/") ? prefix : prefix + "/");
        });
    });
}

Value sealed_policy(const Value& raw) {
    const auto policy = record::read("BrowserConfig", raw);
    for (const char* key : {"executable", "isolator", "work_directory", "sandbox_work_directory"})
        need(starts_with(policy.str(key), "/"), "browser: the paths are absolute");
    const auto inside = policy.str("sandbox_work_directory");
    need(starts_with(inside, "/run/") && inside.size() > 5 && inside.size() <= 32 && inside.find('/', 5) == std::string::npos,
         "browser.sandbox_work_directory is one short folder in /run");
    need(distinct(texts(policy, "resource_types")), "browser.resource_types repeats a type");
    for (const auto& type : texts(policy, "resource_content_types"))
        need(!type.empty() && type.find(';') == std::string::npos, "browser.resource_content_types holds plain types, without parameters");
    need(!given(policy, "ready_selector") || !py_strip(policy.str("ready_selector")).empty(), "browser.ready_selector is not blank");
    need(policy.find("settle_seconds")->as_number() < policy.find("timeout_seconds")->as_number(), "browser.settle_seconds is below timeout_seconds");
    need(policy.integer("max_protocol_bytes") >= 2 * std::max(policy.integer("max_input_bytes"), policy.integer("max_rendered_bytes")),
         "browser.max_protocol_bytes is at least twice max_input_bytes and max_rendered_bytes");
    return policy;
}

Value human_policy(const Value& raw) {
    const auto policy = record::read("HumanBrowserConfig", raw);
    const auto adapter = policy.str("adapter");
    const bool own = adapter == "devtools", page = adapter == "patchright_page";
    const auto* downloads = table(policy, "downloads");
    const auto* navigation = table(policy, "navigation");
    const auto& pagination = list(policy, "pagination");
    const auto* tor = table(policy, "tor_verification");
    need(own == (policy.str("driver_version") == kDriver), "human_browser.driver_version belongs to another adapter");
    if (page) need(!given(policy, "control_endpoint"), "human_browser.control_endpoint is not for patchright_page");
    else {
        static const Regex form(R"(\Awss?://(\[[0-9A-Fa-f:.]+\]|[0-9.]+):([0-9]{1,5})/devtools/browser/[A-Za-z0-9_-]+\z)");
        const auto match = form.search(policy.str("control_endpoint"));
        auto host = match ? match->group(1) : "";
        if (starts_with(host, "[")) host = host.substr(1, host.size() - 2);
        need(match && loopback(host) && std::stoi(match->group(2)) >= 1 && std::stoi(match->group(2)) <= 65535,
             "human_browser.control_endpoint is this machine's own ws://127.0.0.1:PORT/devtools/browser/ID");
    }
    std::set<Origin> origins;
    for (const auto& one : list(policy, "origins")) {
        const auto url = one.str("origin");
        const auto key = origin_of(url);
        const auto parts = url_split(url);
        const auto prefixes = texts(one, "path_prefixes");
        need(key && (parts.path.empty() || parts.path == "/") && parts.query.empty() && parts.fragment.empty(), "human_browser.origins: an origin is a scheme and a host");
        need(std::get<0>(*key) != "http" || one.find("allow_http")->as_bool(), "human_browser.origins: plain http needs allow_http = true");
        need(origins.insert(*key).second, "human_browser.origins names an origin twice");
        need(policy.str("declared_route") == "tor" || !ends_with(std::get<1>(*key), ".onion"), "human_browser.origins: an onion site needs declared_route = \"tor\"");
        const auto base = ends_with(url, "/") ? url.substr(0, url.size() - 1) : url;
        need(distinct(prefixes) && std::all_of(prefixes.begin(), prefixes.end(), [&](const auto& path) {
            return starts_with(path, "/") && path.find_first_of("?#%") == std::string::npos && safe_path(base + path) == path;
        }), "human_browser.origins: path_prefixes are different plain paths");
    }
    need(distinct(texts(policy, "assistance_reasons")), "human_browser.assistance_reasons repeats a reason");
    need(texts(policy, "assistance_reasons").empty() == (policy.integer("max_assistance_attempts") == 0),
         "human_browser: assistance_reasons and max_assistance_attempts go together");
    const auto actions = [&](const json::Array& all, const char* why) {
        std::set<std::string> sources;
        for (const auto& one : all)
            need(exact(one.str("source_url")) && exact(one.str("navigation_url")) && permits(policy, one.str("source_url")) &&
                     permits(policy, one.str("navigation_url")) && sources.insert(one.str("source_url")).second, why);
    };
    if (downloads) {
        const auto types = texts(*downloads, "navigation_content_types");
        const auto& all = list(*downloads, "actions");
        need(adapter != "patchright_cdp", "human_browser.downloads are not for patchright_cdp");
        need(own == (downloads->str("adapter_revision") == kResponseStream), "human_browser.downloads.adapter_revision belongs to another adapter");
        need(!all.empty() || !types.empty(), "human_browser.downloads needs actions or navigation_content_types");
        need(distinct(types), "human_browser.downloads.navigation_content_types repeats a format");
        actions(all, "human_browser.downloads.actions: each names its own pages, inside the origins");
        for (const auto& one : all)
            need(given(one, "selector") || one.str("navigation_url") == one.str("source_url"), "human_browser.downloads.actions: without a selector the page is the file itself");
        if (const auto* shown = table(*downloads, "inline")) {
            const auto formats = texts(*shown, "content_types");
            need(own == (shown->str("adapter_revision") == kResponseStream), "human_browser.downloads.inline.adapter_revision belongs to another adapter");
            need(distinct(formats) && std::all_of(formats.begin(), formats.end(), [&](const auto& one) { return names(*downloads, "navigation_content_types", one); }),
                 "human_browser.downloads.inline.content_types are among navigation_content_types");
        }
    }
    need(!navigation || adapter != "patchright_cdp", "human_browser.navigation is not for patchright_cdp");
    need(pagination.empty() || (navigation && !downloads), "human_browser.pagination needs navigation, and no downloads");
    actions(pagination, "human_browser.pagination: each names its own pages, inside the origins");
    for (const auto& one : pagination) need(one.str("source_url") != one.str("navigation_url"), "human_browser.pagination: a page is not reached from itself");
    if (tor) {
        const auto proxy = url_split(tor->str("proxy_url")), probe = url_split(tor->str("probe_url"));
        need(policy.str("declared_route") == "tor" && adapter != "patchright_cdp" && navigation && permits(policy, tor->str("probe_url")),
             "human_browser.tor_verification needs declared_route = \"tor\", navigation, and an origin that holds probe_url");
        need(proxy.scheme == "socks5" && loopback(proxy.hostname()) && proxy.port() > 0 && proxy.path.empty() && proxy.query.empty() &&
                 proxy.fragment.empty() && proxy.netloc.find('@') == std::string::npos, "human_browser.tor_verification.proxy_url is this machine's own socks5://127.0.0.1:PORT");
        need(probe.scheme == "https" && !probe.hostname().empty() && probe.netloc.find('@') == std::string::npos && probe.fragment.empty(),
             "human_browser.tor_verification.probe_url is an https address");
        need(tor->str("required_resolver_rule") == "MAP * ~NOTFOUND, EXCLUDE " + proxy.hostname(),
             "human_browser.tor_verification.required_resolver_rule keeps every name but the proxy's from being looked up here");
    }
    return policy;
}

std::string redirect_target(const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers) {
    std::string found;
    for (const auto& [name, value] : headers) {
        if (ascii_lower(name) != "location") continue;
        if (!found.empty() || py_strip(value).empty()) return "";
        found = value;
    }
    return found.empty() ? "" : url_defrag(url_join(url, found));
}

void check_render(const Value& render, const Value* policy, int max_redirects) {
    const auto html = record::unpack(render.str("html"));
    need(!html.empty() && sha256_hex(html) == render.str("html_sha256"), "the rendered page does not match its digest");
    need(render.str("parent_network_namespace") != render.str("worker_network_namespace"), "the browser had no network of its own");
    const auto& resources = list(render, "resources");
    const auto address = [](const Value& one) {
        std::vector<std::pair<std::string, std::string>> headers;
        for (const auto& pair : list(one, "headers")) headers.emplace_back(pair.as_array()[0].as_string(), pair.as_array()[1].as_string());
        return redirect_target(one.str("url"), headers);
    };
    for (size_t i = 0; i < resources.size(); ++i) {
        const auto& one = resources[i];
        const auto body = record::unpack(one.str("body"));
        const bool refused = given(one, "refusal"), moved = redirect_status(static_cast<int>(one.integer("status")));
        if (refused) {
            need(body.empty() && list(one, "headers").empty() && !given(one, "status") && !given(one, "source_sha256") && !given(one, "content_type") &&
                     !given(one, "final_url") && !given(one, "transport") && !given(one, "source_session"), "a refused file cannot hold content");
        } else {
            need(one.str("method") == "GET" && given(one, "status") && !one.str("final_url").empty() && !one.str("content_type").empty() &&
                     one.str("source_sha256") == sha256_hex(body), "a page's file does not match its digest");
            need(!moved || !address(one).empty(), "a redirect names no address");
        }
        if (given(one, "source_session"))
            need(one.find("source_session")->str("request_url") == one.str("final_url"), "a session belongs to another file");
        if (given(one, "redirected_from")) {
            const auto from = static_cast<size_t>(one.integer("redirected_from"));
            need(from < i, "a redirect refers to a later file");
            const auto& before = resources[from];
            need(!given(before, "refusal") && redirect_status(static_cast<int>(before.integer("status"))) && address(before) == one.str("url") &&
                     before.str("resource_type") == one.str("resource_type") && one.str("method") == "GET", "a redirect does not follow from its file");
        }
        if (policy && !refused)
            need(names(*policy, "resource_types", one.str("resource_type")) && (moved || names(*policy, "resource_content_types", one.str("content_type"))) &&
                     static_cast<long long>(body.size()) <= policy->integer("max_input_bytes") && one.str("url") == one.str("final_url"),
                 "a page's file does not fit the settings");
        if (policy && !refused && max_redirects >= 0) {
            std::set<std::string> urls{one.str("url")};
            const Value* at = &one;
            for (int hops = 0; given(*at, "redirected_from");) {
                at = &resources[static_cast<size_t>(at->integer("redirected_from"))];
                need(++hops <= max_redirects && urls.insert(at->str("url")).second, "a page's file was redirected too often");
            }
        }
    }
    if (policy)
        need(render.str("config_digest") == record::digest(*policy) && render.str("browser_sha256") == policy->str("executable_sha256") &&
                 static_cast<long long>(html.size()) <= policy->integer("max_rendered_bytes") &&
                 static_cast<long long>(resources.size()) <= policy->integer("max_resources"), "the rendered page does not fit the settings");
}

void check_tor_switches(const Value& arguments, const Value& tor) {
    const std::map<std::string, std::string> wanted{
        {"--proxy-server", tor.str("proxy_url")}, {"--proxy-bypass-list", "<-loopback>"}, {"--host-resolver-rules", tor.str("required_resolver_rule")}};
    static const std::set<std::string> other{"--no-proxy-server", "--proxy-auto-detect", "--proxy-pac-url", "--ignore-certificate-errors",
                                             "--ignore-certificate-errors-spki-list", "--allow-insecure-localhost"};
    std::map<std::string, std::string> found;
    need(arguments.is_array(), "the browser does not say how it was started");
    for (const auto& one : arguments.as_array()) {
        const auto text = one.is_string() ? one.as_string() : "";
        const auto name = text.substr(0, text.find('='));
        need(!other.contains(name), "the browser was started with another way out than Tor");
        if (wanted.contains(name)) need(found.emplace(name, text.size() > name.size() ? text.substr(name.size() + 1) : "").second, "the browser was started with two proxies");
    }
    need(found == wanted, "the browser was not started to go through Tor alone");
}

void check_tor_proof(const Value& tor) {
    const auto& policy = *tor.find("policy");
    const auto body = tor.str("probe_body");
    need(!body.empty() && static_cast<long long>(body.size()) <= policy.integer("max_probe_bytes") && sha256_hex(body) == tor.str("probe_sha256"),
         "the Tor probe does not match its digest");
    Value said;
    try { said = json::parse(body); } catch (const std::exception&) {}
    const auto* yes = said.is_object() ? said.find("IsTor") : nullptr;
    const auto* ip = said.is_object() ? said.find("IP") : nullptr;
    need(yes && yes->is_bool() && yes->as_bool() && ip && ip->is_string() && is_public_address(ip->as_string()), "the probe page does not say that this is Tor");
    const auto& chain = *tor.find("navigation");
    const auto url = policy.str("probe_url");
    check_chain(chain);
    need(chain.str("request_url") == url && chain.str("final_url") == url && list(chain, "hops").size() == 1, "the Tor probe was redirected");
    const auto& network = *tor.find("network");
    const auto& answer = *network.find("response");
    const auto from = [&](const char* key) { return answer.find(key)->as_bool(); };
    need(network.str("requestId") == list(chain, "hops")[0].str("network_id") && answer.str("url") == url && answer.integer("status") == 200 &&
             answer.str("mimeType") == "application/json" && !from("fromDiskCache") && !from("fromPrefetchCache") && !from("fromServiceWorker"),
         "the Tor probe did not come over the network");
}

void check_assistance(const Value& request, const Value& policy) {
    need(same_policy(request, policy) && names(policy, "assistance_reasons", request.str("reason")) && permits(policy, request.str("request_url")) &&
             permits(policy, request.str("final_url")) && request.integer("observed_dom_bytes") <= policy.integer("max_dom_bytes"),
         "a request for help does not fit the settings");
    // The page that stopped the browser is the asked one, or the one its file or its next page is clicked on.
    auto root = request.str("request_url");
    const auto* chain = table(request, "navigation");
    if (const auto* downloads = table(policy, "downloads"))
        if (const auto* action = action_for(*downloads, "actions", root); action && given(*action, "selector")) root = action->str("navigation_url");
    if (const auto* turn = action_for(policy, "pagination", root); turn && chain && chain->str("request_url") == turn->str("navigation_url")) root = chain->str("request_url");
    check_navigation(chain, policy, root, request.str("final_url"));
}

void check_capture(const Value& evidence, const Value& policy) {
    need(same_policy(evidence, policy) && evidence.str("driver_version") == policy.str("driver_version") &&
             evidence.str("adapter_revision") == policy.str("adapter_revision") && evidence.str("declared_route") == policy.str("declared_route") &&
             permits(policy, evidence.str("request_url")) && permits(policy, evidence.str("final_url")), "the page does not fit the browser's settings");
    check_route(evidence, policy);
    check_navigation(table(evidence, "navigation"), policy, evidence.str("request_url"), evidence.str("final_url"));
    const auto how = evidence.str("acquisition");
    if (how == "browser_response") return check_shown(evidence, policy);
    check_helped(evidence, policy);
    how == "browser_dom" ? check_dom(evidence, policy) : check_download(evidence, policy);
}

void check_capture_body(const std::string& body, const Value& evidence) {
    if (evidence.str("acquisition") == "browser_dom") {
        need(static_cast<long long>(body.size()) == evidence.integer("dom_bytes") && sha256_hex(body) == evidence.str("dom_sha256") && utf8_sanitize(body) == body,
             "the page does not match its digest");
        return;
    }
    need(static_cast<long long>(body.size()) == evidence.integer("file_bytes") && sha256_hex(body) == evidence.str("file_sha256") &&
             media_seen(body, evidence.str("content_type")) == evidence.str("media_observation"), "the file does not match its digest and format");
}

void check_rows(const Value& config, const std::vector<const Value*>& rows) {
    // A log keeps its settings with sorted keys; a digest is taken over them in their own order.
    std::optional<Value> held, own;
    if (const auto* one = table(config, "human_browser")) held = human_policy(*one);
    if (const auto* one = table(config, "browser")) own = sealed_policy(*one);
    const auto* policy = held ? &*held : nullptr;
    const auto* sealed = own ? &*own : nullptr;
    std::set<std::string> captures;
    std::map<std::string, long long> moves, reads, moved, read;
    const auto count = [&](const Value* chain) {
        if (chain) for (const auto& hop : list(*chain, "hops")) ++moved[hop.str("url")];
    };
    const auto covered = [](const auto& used, const auto& entered) {
        return std::all_of(used.begin(), used.end(), [&](const auto& one) {
            const auto found = entered.find(one.first);
            return found != entered.end() && found->second >= one.second;
        });
    };
    for (const auto* row : rows) {
        if (const auto* render = table(*row, "rendered")) check_render(*render, sealed);
        const auto* evidence = table(*row, "human_browser");
        const auto& helped = list(*row, "human_assistance");
        const bool refused = given(*row, "refusal");
        if (const auto* action = table(*row, "browser_action")) {
            need(row->str("event") == "policy" && row->str("url") == action->str("url") && !given(*row, "route") && !given(*row, "status") &&
                     !row->integer("bytes_read") && !evidence && !refused && row->str("reason") == "browser_source_action_reserved",
                 "a move that is only entered has no answer yet");
            need(policy && table(*policy, "navigation") && action->str("policy_digest") == record::digest(*policy) &&
                     action->str("target_id") == policy->str("target_id") && permits(*policy, action->str("url")), "a move of the browser does not fit the settings");
            ++(action->str("action") == "main_frame_navigation" ? moves : reads)[action->str("url")];
        }
        if (row->str("route") == "human_browser_dom" || evidence || !helped.empty()) {
            need(row->str("event") == "fetch" && !given(*row, "status") && !given(*row, "transport") && !given(*row, "rendered") && !given(*row, "source_session"),
                 "a page from a person's browser is no HTTP answer");
            need(refused == !evidence && (helped.empty() || refused), "a page from a person's browser needs its record or a refusal, not both");
        }
        if (evidence) {
            need(row->str("url") == evidence->str("request_url") &&
                     row->integer("bytes_read") == evidence->integer("collector_dom_bytes_read") + evidence->integer("collector_file_bytes_read") +
                                                       (evidence->str("acquisition") == "browser_response" ? probe_size(*evidence) : 0), "the row and its record tell of different pages");
            need(policy, "a page from a person's browser needs its settings in the log");
            check_capture(*evidence, *policy);
            count(table(*evidence, "navigation"));
            count(table(*evidence, "landing_navigation"));
            if (const auto* turned = table(*evidence, "pagination")) count(table(*turned, "landing_navigation"));
            if (const auto* tor = table(*evidence, "tor")) count(table(*tor, "navigation"));
            for (const auto& one : list(*evidence, "assistance")) count(table(*one.find("request"), "navigation"));
            // Our own driver reads the bytes that the browser received; the Python one asks for them a second time.
            if (evidence->str("response_adapter_revision") == "ghimera-browser-fetch-stream/1" && table(*evidence, "navigation"))
                ++read[evidence->str("final_url")];
            need(captures.insert(evidence->str("capture_id")).second, "a capture stands in the log twice");
        }
        if (!helped.empty()) {
            need(policy && static_cast<long long>(helped.size()) <= policy->integer("max_assistance_attempts"), "more help was asked than the settings allow");
            long long attempt = 0, bytes = 0;
            for (const auto& one : helped) {
                const auto& request = *one.find("request");
                check_assistance(request, *policy);
                count(table(request, "navigation"));
                bytes += request.integer("observed_dom_bytes");
                need(request.integer("attempt") == ++attempt && request.str("request_url") == row->str("url") &&
                         request.str("capture_id") == helped.front().find("request")->str("capture_id") &&
                         (attempt == 1 || helped[static_cast<size_t>(attempt) - 2].str("action") == "resume"), "the requests for help do not follow each other");
            }
            need(captures.insert(helped.front().find("request")->str("capture_id")).second, "a capture stands in the log twice");
            need(bytes <= row->integer("bytes_read"), "the bytes read do not add up");
        }
        need(covered(read, reads), "a document was asked for a second time without an entry in the log");
        need(covered(moved, moves), "the browser moved without an entry in the log");
    }
}

}  // namespace ghn::browser
