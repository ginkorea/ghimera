#include "runner_pages.hpp"

#include <algorithm>
#include <memory>

#include "api.hpp"
#include "attended.hpp"
#include "browser_log.hpp"
#include "browser_records.hpp"
#include "credentials.hpp"
#include "documents.hpp"
#include "fetch.hpp"
#include "html.hpp"
#include "discovery_links.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "profile_reader.hpp"
#include "api_page.hpp"
#include "media.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "refusals.hpp"
#include "source_feeds.hpp"
#include "source_rules.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using record::given;

namespace {

// The refusal words of the Python core for what the runner says about a page.
std::string refusal_code(const std::string& reason) {
    static const std::map<std::string, std::string> known{
        {"robots_disallowed", "robots_disallowed"}, {"robots_wait", "robots_disallowed"}, {"blocked", "challenge_not_solved"},
        {"terms_undecided", "out_of_scope"}, {"terms_refused", "out_of_scope"}, {"out_of_scope", "out_of_scope"}, {"redirect_out_of_scope", "out_of_scope"},
        {"port_not_allowed", "out_of_scope"}, {"invalid_url", "out_of_scope"}, {"content_type_unwanted", "content_type_unwanted"},
        {"binary_document", "content_type_unwanted"}, {"extraction_failed", "extraction_failed"}, {"tor_unavailable", "tor_unavailable"},
        {"session_unavailable", "source_session_unavailable"}, {"attended_browser_unavailable", "adapter_contract"}};
    const auto found = known.find(reason);
    return found != known.end() ? found->second : refusal_sentence(reason).empty() ? "fetch_failed" : reason;
}

std::string refusal_words(const json::Value& refusal) {
    return refusal.str("detail").empty() ? refusal.str("reason") : refusal.str("reason") + ": " + refusal.str("detail");
}

std::string key_of(const KeptPage& page) { return page.sha256 + " " + page.url; }

bool onion(const std::string& host) { return ends_with(host, ".onion"); }

// Who an address was asked as: another name, account or route may be shown another page.
std::string asked_as(const FetchRequest& request) {
    auto who = request.profile + "\n" + request.user_agent;
    for (const auto& one : request.credentials) who += "\n" + one.name + " " + sha256_hex(one.value);
    return who;
}

json::Array kept_headers(const Response& response) {
    json::Array out;
    for (const auto& name : kept_header_names())
        if (const auto found = response.headers.find(name); found != response.headers.end()) out.push_back(json::Array{name, utf8_sanitize(found->second)});
    return out;
}

}  // namespace

namespace {

void read_http(const json::Value& raw, RunnerPages::Settings& out) {
    strict::Model h(raw, "http");
    for (const char* wait : {"retry_backoff_seconds", "retry_jitter_seconds"})
        if (h.get(wait)) out.pace.set(wait, std::min(300.0, h.flt(wait, 0, 0, true)));
    for (const auto& [theirs, ours] : {std::pair{"max_response_bytes", "max_body_bytes"}, {"max_header_bytes", "max_header_bytes"}, {"max_redirects", "max_redirects"}})
        if (h.get(theirs)) out.watch.set(ours, *h.get(theirs));
    if (h.get("robots_cache_seconds")) out.robots.set("cache_seconds", static_cast<long long>(std::clamp(h.flt("robots_cache_seconds", 0, 0, true), 60.0, 86400.0)));
    if (const auto* robots = h.get("robots"); robots && robots->is_object()) {
        if (const auto name = robots->str("product_token"); !name.empty()) out.robots.set("name", name);
        if (const auto* decision = robots->find("decision"); robots->str("mode") == "recorded_override" && decision && decision->is_object()) {
            out.robots_override = fields({{"mode", "override"}, {"reason", decision->str("reason")}, {"decided_by", decision->str("decided_by")}});
            out.robots_note = "robots_override:" + decision->str("decision_id") + ":" + decision->str("decided_by") + ":" + decision->str("reason");
            for (const auto& host : decision->find("allowed_hosts")->as_array()) out.overridden_hosts.push_back(host.as_string());
        }
    }
}

}  // namespace

RunnerPages::Settings page_settings(const json::Value& recipe) {
    RunnerPages::Settings out;
    if (const auto* raw = recipe.find("extraction"); raw && raw->is_object())
        for (const auto& [theirs, ours] : {std::pair{"default_encoding", "default_encoding"}, {"max_input_bytes", "max_input_bytes"}, {"max_text_chars", "max_text_chars"},
                                           {"max_links", "max_links"}, {"generic_body_selectors", "generic_body"}, {"excluded_tags", "excluded_tags"}})
            if (const auto* value = raw->find(theirs)) out.extraction.set(ours, *value);
    if (const auto* raw = recipe.find("extraction"); raw && raw->is_object()) {
        auto told = json::Value::object();
        for (const auto& [theirs, ours] : {std::pair{"languages", "languages"}, {"language_max_chars", "max_chars"}, {"language_min_chars", "min_chars"},
                                           {"language_min_confidence", "min_confidence"}, {"language_min_margin", "min_margin"}})
            if (const auto* value = raw->find(theirs)) told.set(ours, *value);
        if (told.size()) out.extraction.set("detect_language", std::move(told));
        // Python prunes every page, or with a fast reader only one that gave it little text.
        auto strong = json::Value::object();
        for (const auto& [theirs, ours] : {std::pair{"pruning_threshold", "threshold"}, {"pruning_threshold_type", "threshold_type"}, {"min_word_threshold", "min_words"}})
            if (const auto* value = raw->find(theirs)) strong.set(ours, *value);
        const auto* fast = raw->find("fast_reader");
        if (fast && fast->is_object()) strong.set("min_text_chars", *fast->find("min_text_chars"));
        else fast = nullptr;
        if (strong.size()) {
            strong.set("when", fast ? "thin" : "always");
            if (const auto* seconds = raw->find("timeout_seconds")) strong.set("timeout_seconds", *seconds);
            out.extraction.set("strong_reader", std::move(strong));
        }
        const auto* recovery = raw->find("recovery");
        out.profiles_only = recovery && recovery->is_object() && recovery->str("mode") == "disabled";
    }
    if (const auto* raw = recipe.find("extraction"); raw && raw->is_object() && raw->find("profiles"))
        for (const auto& profile : raw->find("profiles")->as_array()) {
            auto own = fields({{"site_id", profile.str("profile_id")}, {"body", profile.str("body")}});
            for (const auto& [theirs, ours] : {std::pair{"title", "title"}, {"byline", "author"}, {"date", "published"}})
                if (!profile.str(theirs).empty()) own.set(ours, profile.str(theirs));
            if (const auto percent = raw->integer("locator_min_percent"); percent > 0) own.set("relocate_min_percent", percent);
            if (const auto* drift = raw->find("locator_drift"); drift && drift->is_object()) own.set("selector_miss_limit", drift->integer("consecutive_miss_limit"));
            if (const auto* mapping = profile.find("comments")) own.set("comments", *mapping);
            if (const auto* native = profile.find("native_reader"); native && native->is_object())
                if (const auto* site = native->find("site"); site && site->is_object())
                    if (const auto* spec = site->find("extraction"); spec && spec->is_object())
                        for (const auto& [key, value] : spec->members()) {
                            if (key == "language" || key == "timezone") own.set(key, value);
                            if (key == "drop" || key == "body" || key == "title" || key == "author" || key == "published")
                                own.set(key, value);
                        }
            out.profiles.emplace(profile.str("host"), std::move(own));
        }
    strict::Model m(recipe, "");
    if (m.get("per_host_delay_seconds")) {
        const auto delay = std::max(1.0, m.flt("per_host_delay_seconds", 0, 0, true));
        out.pace = fields({{"min_delay_seconds", delay}, {"max_delay_seconds", std::max(9.0, delay)}});
    }
    if (m.get("request_timeout_seconds")) out.timeout_seconds = std::min(600.0, m.flt("request_timeout_seconds", 0, 0, false));
    if (const auto profile = m.str("impersonation_profile", ""); impersonation_profile_known(profile)) out.impersonation_profile = profile;
    out.user_agent = m.str("user_agent", "");
    if (std::any_of(out.user_agent.begin(), out.user_agent.end(), [](unsigned char c) { return c < 32 || c == 127; })) strict::refuse("user_agent", "is one line");
    if (m.get("retry_budget")) out.pace.set("max_retries", *m.get("retry_budget"));
    if (const auto* raw = m.get("cadence"); raw && !raw->is_null()) {
        const auto cadence = read_cadence(*raw);
        const auto delay = std::max(1.0, m.flt("per_host_delay_seconds", 1, 0, true));
        out.pace.set("min_delay_seconds", delay);
        out.pace.set("max_delay_seconds", delay + cadence.find("jitter_seconds")->as_number());
        for (const auto& [theirs, ours] : {std::pair{"throttle_statuses", "throttle_statuses"}, {"throttle_base_seconds", "backoff_seconds"}, {"throttle_multiplier", "backoff_multiplier"},
                                           {"max_backoff_seconds", "backoff_max_seconds"}, {"respect_retry_after", "respect_retry_after"}}) out.pace.set(ours, *cadence.find(theirs));
    }
    if (const auto* raw = m.get("source_feeds"); raw && !raw->is_null()) out.feeds = read_source_feeds(*raw);
    if (const auto* raw = m.get("transport"); raw && !raw->is_null()) out.transport = read_transport(*raw);
    if (const auto* raw = m.get("source_sessions"); raw && !raw->is_null()) out.sessions = read_sessions(*raw);
    if (const auto* raw = m.get("http"); raw && raw->is_object()) read_http(*raw, out);
    if (const auto* raw = recipe.find("extraction"); raw && raw->is_object() && raw->find("profiles"))
        for (const auto& profile : raw->find("profiles")->as_array())
            if (profile.has("native_reader")) install_reader(out, profile, recipe);
    // Tried on a made-up page, so that a setting the reader does not take is said before anything is asked.
    auto site = json::Value::object();
    for (const auto& [key, value] : std::initializer_list<json::Member>{{"site_id", "recipe"}, {"hosts", strings({"page.invalid"})}, {"extraction", out.extraction}, {"pace", out.pace},
                                                                        {"seeds", json::Array{fields({{"url", "https://page.invalid/"}, {"kind", "item"}})}}}) site.set(key, value);
    if (out.robots.size()) site.set("robots", out.robots);
    auto watch = out.watch;
    for (const auto& [key, value] : std::initializer_list<json::Member>{{"schema", "ghimera.watch/2"}, {"watch_id", "question"}, {"title", "question"}, {"record_source", "web_news"}, {"schedule", "0 0 1 1 *"}, {"sites", json::Array{site}}}) watch.set(key, value);
    try {
        spec_from_value(watch);
        for (const auto& [host, profile] : out.profiles) {
            if (const auto* mapping = profile.find("comments")) {
                auto& sample = watch.find("sites")->as_array().front();
                sample.set("comments", *mapping);
                spec_from_value(watch);
            }
        }
    }
    catch (const SpecError& e) { throw SpecError(std::string("the recipe's page settings, as this program's reader takes them: ") + e.what()); }
    return out;
}

// The line to the net for one page, and the browsers' word of what they did: each request goes into the log in the
// order it was made, and the last answer waits until it is known whether the runner takes the page.
class RunnerPages::Asking : public Transport, public BrowserLog {
public:
    Asking(RunnerPages& pages, std::string url, StepLog& log, RunSpend& spend) : pages_(pages), wanted_(std::move(url)), log_(log), spend_(spend) {}

    struct Answer {
        Response response;
        json::Value transport, session, refresh;
    };

    std::string impersonation(const std::string& profile) const override { return pages_.net_.impersonation(profile); }

    Response get(const FetchRequest& asked) override {
        auto request = asked;
        request.user_agent = pages_.settings_.user_agent;
        if (ends_with(url_split(asked.url).path, "/robots.txt") && asked.url != wanted_) return pages_.net_.get(request);
        flush();
        // Each address of a redirect is asked for in its own turn, with its own session.
        request.follow_to = [](const std::string&) { return false; };
        Answer answer;
        answer.transport = transport_of(request);
        for (const auto& policy : pages_.settings_.sessions)
            if (session_permits(policy, request.url)) answer.session = session_use(policy, request.url);
        if (!answer.session.is_null()) {
            const auto reader = pages_.settings_.readers.find(url_host(request.url));
            if (reader != pages_.settings_.readers.end()) {
                const auto* seed = seed_at(reader->second, request.url);
                if (reader->second.dynamic || (seed && seed->api && seed->api->public_cursor))
                    throw GhimeraRefused("out_of_scope","public acquisition cannot use a source session");
            }
        }
        if (!answer.session.is_null())
            for (const auto& [name, variable] : bound_credentials().sources.at(answer.session.str("session_id"))) {
                auto secret = read_api_secret(variable);
                if (!secret) throw GhimeraRefused("source_session_unavailable", "the environment variable " + variable + " is not set");
                request.credentials.push_back({name, std::move(*secret), {"/"}});  // for this one address, which the policy names
            }
        auto* versions = pages_.settings_.versions;
        const bool chosen = versions && versions->wants(request.url);
        const std::string route = request.proxy.empty() ? "http" : "tor", who = chosen ? asked_as(request) : "";
        json::Value held;
        if (chosen) {
            try { held = versions->latest(request.url, route, who); } catch (const std::exception& e) { throw GhimeraRefused("fetch_failed", refusal_detail(e.what())); }
            if (held.is_object())
                for (const auto& [theirs, ours] : {std::pair{"etag", "If-None-Match"}, {"last-modified", "If-Modified-Since"}})
                    for (const auto& header : held.find("page")->find("headers")->as_array())
                        if (header.as_array()[0].as_string() == theirs) request.headers.emplace_back(ours, header.as_array()[1].as_string());
        }
        ++spend_.fetches;
        const auto began = now_seconds();
        auto row = step("fetch", "route_result", {{"url", request.url}, {"route", route}, {"transport", answer.transport}});
        if (!answer.session.is_null()) row.set("source_session", answer.session);
        const auto took = [&] { row.set("latency_seconds", std::max(0.0, now_seconds() - began)); };
        try {
            answer.response = pages_.net_.get(request);
        } catch (const FetchError& e) {
            const std::string code = starts_with(e.what(), "tor:") ? "tor_unavailable" : starts_with(e.what(), "guard") ? "out_of_scope" : "fetch_failed";
            took();
            row.set("reason", code);
            row.set("refusal", code);
            row.set("detail", refusal_detail(e.what()));
            log_.append(std::move(row));
            throw;
        }
        took();
        auto& response = answer.response;
        spend_.bytes_read += static_cast<long long>(response.body.size());
        if (response.status) row.set("status", response.status);
        row.set("bytes_read", response.body.size());
        waiting_ = std::move(row);
        if (chosen) keep(request.url, route, who, held, answer);
        const auto given = response;
        const bool page = request.url == wanted_;
        if (page && redirect_status(response.status) && !response.header("location").empty()) wanted_ = url_defrag(url_join(response.final_url, response.header("location")));
        if (page) answers_.push_back(std::move(answer));
        return given;
    }

    // The end of the page: what the runner refused it for belongs to the last answer.
    void finish(const std::string& code = "", const std::string& detail = "") {
        if (waiting_.is_object() && !code.empty()) {
            waiting_.set("reason", code);
            waiting_.set("refusal", code);
            if (!detail.empty()) waiting_.set("detail", refusal_detail(detail));
        }
        flush();
    }

    void seen_in_browser(const std::string& url, const BrowserCapture& seen, double seconds) override {
        BrowserLog::seen_in_browser(url, seen, seconds);
        spend_.bytes_read += seen.bytes_read;
        human = seen.evidence;
        Answer answer;
        answer.response.url = url;
        answer.response.final_url = seen.evidence.str("final_url");
        answer.response.headers["content-type"] = seen.content_type == "text/html" ? "text/html; charset=utf-8" : seen.content_type;
        answer.response.body = seen.body;
        answers_.push_back(std::move(answer));
    }
    void browser_refused(const std::string& url, const CaptureRefused& why, double seconds) override {
        BrowserLog::browser_refused(url, why, seconds);
        spend_.bytes_read += why.bytes_read;
        refused = {why.code(), why.detail()};
    }

    // The page's own answer: the one that the browser says it ran, or the last.
    const Answer* answer() const {
        if (rendered.is_object())
            for (const auto& one : answers_) if (one.response.final_url == rendered.str("source_url") && sha256_hex(one.response.body) == rendered.str("source_sha256")) return &one;
        return answers_.empty() ? nullptr : &answers_.back();
    }

    json::Value human, rendered;
    std::pair<std::string, std::string> refused;

protected:
    void enter(json::Value row) override {
        flush();
        if (const auto* render = row.find("rendered")) rendered = *render;
        const bool guarded = pages_.options_.attended && pages_.options_.attended->guarded();
        if (row.has("browser_action") || (row.str("event") == "fetch" && !guarded)) ++spend_.fetches;  // a move is counted by its own row
        log_.append(std::move(row));
    }
    long long max_row_bytes() const override { return pages_.settings_.max_row_bytes; }

private:
    void flush() {
        if (waiting_.is_object()) log_.append(std::exchange(waiting_, {}));
    }
    void keep(const std::string& url, const std::string& route, const std::string& who, const json::Value& held, Answer& answer) {
        auto& response = answer.response;
        if (response.status != 304 || !held.is_object()) {
            try { pages_.settings_.versions->keep(url, route, who, response); }
            catch (const std::exception& e) { throw GhimeraRefused("fetch_failed", refusal_detail(std::string("the original could not be kept: ") + e.what())); }
            return;
        }
        // The site says that the version kept last is still the page.
        answer.refresh = pages_.settings_.versions->use_of(held);
        flush();
        log_.append(step("policy", "source_refresh_revalidated", {{"url", url}, {"source_refresh", answer.refresh}}));
        const auto& page = *held.find("page");
        response.status = 200;
        response.final_url = url;
        response.body = record::unpack(page.str("body"));
        response.headers.clear();
        for (const auto& header : page.find("headers")->as_array()) response.headers[header.as_array()[0].as_string()] = header.as_array()[1].as_string();
    }
    static json::Value transport_of(const FetchRequest& request) {
        const bool tor = !request.proxy.empty(), dark = onion(url_host(request.url));
        return fields({{"schema", "chimera.transport-evidence/1"}, {"mode", tor ? "tor" : "direct"}, {"network_class", dark ? "onion" : "open_web"}, {"connector_revision", tor ? "ghimera-native-tor/1" : "ghimera-native-direct/1"},
                       {"target_dns", dark ? "onion_no_dns" : tor ? "tor_remote_pinned" : "local_pinned"}, {"proxy_endpoint", tor ? json::Value(request.proxy) : json::Value()}});
    }
    RunnerPages& pages_;
    std::string wanted_;
    StepLog& log_;
    RunSpend& spend_;
    json::Value waiting_;
    std::vector<Answer> answers_;
};

RunnerPages::RunnerPages(Transport& net, State& state, Pacer& pacer, const Decisions& decisions, RunnerOptions options, Settings settings)
    : net_(net), state_(state), pacer_(pacer), decisions_(decisions), options_(std::move(options)), settings_(std::move(settings)) {
    for (const auto& [host, reader] : settings_.readers)
        if (reader.dynamic && !options_.browser) throw std::invalid_argument("dynamic listing requires a sealed browser");
    if (!options_.robots) options_.robots = std::make_shared<RobotsCache>();
    options_.site_workers = 1;
    options_.afresh = true;
    if (given(settings_.transport, "tor")) options_.tor_proxy = settings_.transport.find("tor")->str("proxy_endpoint");
    settings_.extraction.set("record_reading", true);
    settings_.extraction.set("link_words", true);
    if (!settings_.extraction.has("detect_language")) settings_.extraction.set("detect_language", json::Value::object());
}

// A site of the person's browser never falls back to an ordinary request, even for a page they did not name.
bool RunnerPages::attended(const std::string& url) const {
    if (!options_.attended) return false;
    const auto& origins = options_.attended->policy().find("origins")->as_array();
    return std::any_of(origins.begin(), origins.end(), [&](const auto& one) { return url_origin(one.str("origin")) == url_origin(url); });
}

std::string RunnerPages::route_of(const std::string& host) const {
    if (onion(host)) return "tor";
    return settings_.transport.is_object() ? transport_route(settings_.transport, host) : "direct";
}

// Where a page goes on over the other route, which the runner leaves to be asked for anew; or nothing.
std::string RunnerPages::turn(const std::string& from, const Response& response, const Scope& scope) const {
    if (!redirect_status(response.status) || response.header("location").empty() || !settings_.transport.is_object()) return "";
    const auto to = url_defrag(url_join(response.final_url, response.header("location")));
    const auto before = url_host(from), after = url_host(to);
    if (!scope.permits(to) || route_of(before) == route_of(after) || !settings_.transport.find("allow_route_change_redirects")->as_bool() ||
        (onion(before) != onion(after) && !settings_.transport.find("allow_cross_network_redirects")->as_bool()) || (starts_with(from, "https:") && !starts_with(to, "https:") && !onion(after))) return "";
    return to;
}

Spec RunnerPages::spec(const std::string& url, const Scope& scope, long long max_bytes, std::string& run_id, StepLog* log) {
    const auto host = url_host(url);
    const bool tabbed = attended(url);
    const auto route = tabbed && options_.attended->through_tor() ? "tor" : route_of(host);
    const auto* tor = route == "tor" && given(settings_.transport, "tor") ? settings_.transport.find("tor") : nullptr;
    if (route == "tor" && !tor && !tabbed) throw PageRefused("tor_required", host + " is read through Tor, and the recipe has no [transport.tor]");
    if (tor && !tor->find(onion(host) ? "allow_onion" : "allow_open_web")->as_bool()) throw PageRefused("out_of_scope", std::string("transport.tor.") + (onion(host) ? "allow_onion" : "allow_open_web") + " is false");
    auto hosts = scope.allowed_hosts;
    const auto reader = settings_.readers.find(host);
    if (reader != settings_.readers.end()) {
        if (!seed_at(reader->second, url)) {
            for (const auto& seed : reader->second.seeds)
                if (seed.api && seed.api->public_cursor && url_split(seed.url).path == url_split(url).path)
                    throw PageRefused("out_of_scope", "unapproved API parameters or origin");
        }
        if (stopped(reader->second, url)) throw PageRefused("out_of_scope", "address excluded by site stop patterns");
        std::erase_if(hosts, [&](const auto& h) { return !reader->second.allows(h); });
    }
    std::erase_if(hosts, [&](const auto& one) { return route_of(one) != route_of(host); });
    auto robots = settings_.robots;
    const auto overridden = [&](const std::string& host) { return std::find(settings_.overridden_hosts.begin(), settings_.overridden_hosts.end(), host) != settings_.overridden_hosts.end(); };
    if (overridden(host)) {
        for (const auto& [key, value] : settings_.robots_override.members()) robots.set(key, value);
        std::erase_if(hosts, [&](const auto& host) { return !overridden(host); });  // a redirect takes the decision nowhere else
        if (log) log->append(step("policy", settings_.robots_note, {{"url", url}}));
    }
    auto site = json::Value::object();
    auto extraction = settings_.extraction;
    std::string site_id = "page";  // the health of a host's own selectors is counted under it
    if (const auto profile = settings_.profiles.find(host); profile != settings_.profiles.end()) {
        for (const auto& [key, value] : profile->second.members()) {
            if (key == "site_id") site_id = value.as_string();
            else if (key == "comments") site.set(key, value);
            else if (key == "language" || key == "timezone") extraction.set(key, value);
            else extraction.set(key, value.is_string() ? json::Value(json::Array{value}) : value);
        }
    }
    for (const auto& [key, value] : std::initializer_list<json::Member>{{"site_id", site_id}, {"hosts", strings(hosts)}, {"seeds", json::Array{fields({{"url", url}, {"kind", "item"}})}},
                                                                        {"extraction", extraction}, {"content_types", strings(scope.content_types)}}) site.set(key, value);
    if (reader != settings_.readers.end()) {
        if (reader->second.robots.crawl_delay) robots.set("crawl_delay", true);
        site.set("stop", strings(reader->second.stop));
        if (const auto* seed = seed_at(reader->second, url);
            (seed && seed->kind == "list") || (!seed && reader->second.discovery_depth && archive_path(url)))
            site.find("extraction")->set("body", strings({"body"}));
    }
    json::Array ports;
    for (const auto port : scope.allowed_ports) {
        const auto& through = tor ? tor->find("allowed_ports")->as_array() : json::Array{};
        if (!tor || std::find(through.begin(), through.end(), json::Value(port)) != through.end()) ports.push_back(port);
    }
    if (ports.empty()) throw PageRefused("out_of_scope", "none of the run's ports is in transport.tor.allowed_ports");
    if (!(json::Value(ports) == json::Value(json::Array{80, 443}))) site.set("ports", ports);
    if (settings_.pace.size()) site.set("pace", settings_.pace);
    if (robots.size()) site.set("robots", robots);
    if (options_.documents) site.set("document_config_sha256", options_.documents->digest());
    if (route == "tor") site.set("route", "tor");
    if (tor)
        site.set("tor", fields({{"open_web", *tor->find("allow_open_web")}, {"onion", *tor->find("allow_onion")}, {"cross_network_redirects", *settings_.transport.find("allow_cross_network_redirects")},
                                {"fresh_circuit", true}, {"check_address", true}, {"connect_timeout_seconds", std::clamp(tor->find("connect_timeout_seconds")->as_number(), 1.0, 300.0)}}));
    if (tabbed) site.set("attended_browser", true);
    else if (options_.browser) site.set("render_html", true), site.set("render_when", "needed");
    {
        std::lock_guard lock(mu_);
        run_id = "page-" + std::to_string(++runs_);
    }
    auto watch = settings_.watch;
    for (const auto& [key, value] : std::initializer_list<json::Member>{{"schema", "ghimera.watch/2"}, {"watch_id", "question"}, {"title", "Question"}, {"record_source", settings_.record_source}, {"schedule", "0 0 1 1 *"},
                                                                        {"timeout_seconds", settings_.timeout_seconds}, {"impersonation_profile", settings_.impersonation_profile}, {"sites", json::Array{site}}}) watch.set(key, value);
    if (max_bytes) watch.set("max_body_bytes", max_bytes);
    auto parsed = spec_from_value(watch);
    if (reader != settings_.readers.end() && reader->second.dynamic) {
        const auto* seed = seed_at(reader->second, url);
        if (seed && seed->kind == "list") {
            if (!options_.browser || tabbed) throw PageRefused("out_of_scope", "dynamic listing requires a sealed browser");
            auto& listing = parsed.sites.front();
            parsed.digest = sha256_hex(parsed.digest + "\n" + settings_.extraction_sha256);
            listing.dynamic = reader->second.dynamic;
            listing.render_when_needed = false;
        }
    }
    return parsed;
}

Response RunnerPages::picture(const std::string& url, const Scope& scope, long long max_bytes, StepLog& log, RunSpend& spend) {
    auto options = options_;
    options.response_only = true;
    options.browser = nullptr;
    auto at = url;
    for (int hops = 0; hops <= 5; ++hops) {
        std::string run_id;
        if (attended(at)) throw AiError("out_of_scope", "a picture is never asked for in a person's own browser");
        const auto watch = spec(at, scope, max_bytes, run_id, &log);
        Asking asking(*this, at, log, spend);
        const auto result = Runner(asking, state_, pacer_, decisions_, options).capture(watch, run_id, {});
        std::string code, detail;
        if (const auto& refusals = result.receipt.find("refusals")->as_array(); !refusals.empty()) { code = refusal_code(refusals.front().str("reason")); detail = refusal_words(refusals.front()); }
        else if (!result.response) code = "fetch_failed";
        else if (result.response->status != 200 && !redirect_status(result.response->status)) { code = "fetch_failed"; detail = "HTTP " + std::to_string(result.response->status); }
        asking.finish(code, detail);
        if (!code.empty()) throw AiError(code, detail);
        if (result.response->status == 200) return *result.response;
        at = url_defrag(url_join(at, result.response->header("location")));
        if (!scope.permits(at)) throw AiError("out_of_scope", "the picture's address leads to a host that is not allowed");
    }
    throw AiError("fetch_failed", "the picture's address leads on more than five times");
}

// Keep the article as the sole source text. A mapped discussion is related
// evidence, bound to the same bytes on a live read and on offline replay.
static json::Value page_with_comments(const RunResult& result) {
    auto page = result.items.front();
    json::Array rows;
    for (size_t i = 1; i < result.items.size(); ++i) {
        const auto& item = result.items[i];
        const auto* thread = item.find("thread");
        if (!thread || thread->str("root_id") != page.str("item_id") || item.str("collected_via") != "comments") continue;
        auto row = fields({{"item_id", item.str("item_id")}, {"text", item.str("text")}});
        if (thread->has("parent_id")) row.set("parent_id", thread->str("parent_id"));
        rows.push_back(std::move(row));
    }
    if (!rows.empty()) page.set("comments", std::move(rows));
    return page;
}

KeptPage RunnerPages::fetch(const std::string& url, const Scope& scope, StepLog& log, RunSpend& spend) {
    auto at = url;
    for (long long turns = 0;; ++turns) {
        std::string run_id;
        std::optional<Spec> watch;
        try { watch = spec(at, scope, 0, run_id, &log); } catch (const SpecError& e) { throw PageRefused("out_of_scope", e.what()); }
        Asking asking(*this, at, log, spend);
        auto options = options_;
        options.browser_log = &asking;
        const auto result = Runner(asking, state_, pacer_, decisions_, options).run(*watch, run_id);
        const auto* answer = asking.answer();
        if (const auto reader = settings_.readers.find(url_host(at)); reader != settings_.readers.end() && answer &&
            answer->response.status >= 300 && answer->response.status < 400 && answer->response.status != 304) {
            const auto* seed = seed_at(reader->second, at);
            if (seed && seed->api && seed->api->public_cursor) throw PageRefused("out_of_scope", "API redirects are not permitted");
        }
        if (const auto next = answer ? turn(at, answer->response, scope) : ""; !next.empty() && turns < watch->max_redirects) {
            asking.finish();
            at = next;
            continue;
        }
        Item found;
        const auto& refusals = result.receipt.find("refusals")->as_array();
        const auto own = std::find_if(refusals.begin(), refusals.end(), [&](const auto& one) { return one.str("url") == at; });
        if (!result.items.empty()) found.item = page_with_comments(result);
        else if (!refusals.empty()) found.refusal = own == refusals.end() ? refusals.front() : *own;
        else found.refusal = fields({{"reason", "extraction_failed"}, {"detail", "the page gave no text"}});
        auto code = found.refusal.is_null() ? "" : refusal_code(found.refusal.str("reason"));
        auto detail = found.refusal.is_null() ? "" : refusal_words(found.refusal);
        if (!asking.refused.first.empty()) std::tie(code, detail) = asking.refused;
        else if (answer && answer->response.truncated && (code.empty() || code == "extraction_failed")) code = "bound_exceeded", detail = "the page is over http.max_response_bytes (" + std::to_string(watch->max_body_bytes) + " bytes)";
        else if (!found.item.is_null() && found.item.find("provider_record")->has("render") && asking.rendered.is_null())
            code = "bound_exceeded", detail = "what the browser made of the page does not fit one row of the run's log (journal.max_record_bytes)";
        const bool unread = code == "extraction_failed" && answer && asking.refused.first.empty();  // it came, and only its text is missing
        asking.finish(unread ? "" : code, detail);
        if (!answer || (!code.empty() && !unread)) throw PageRefused(code.empty() ? "fetch_failed" : code, detail);
        const auto& response = answer->response;
        KeptPage page;
        page.raw = response.body;
        page.sha256 = sha256_hex(page.raw);
        if (asking.human.is_object()) {
            page.url = response.final_url;
            page.about.set("human_browser", asking.human);
            page.response = fields({{"status", {}}, {"content_type", *asking.human.find("content_type")}});
        } else {
            page.url = url_defrag(response.final_url);
            page.about.set("transport", answer->transport);
            for (const auto& [key, value] : {std::pair{"source_session", &answer->session}, {"source_refresh", &answer->refresh}, {"rendered", &asking.rendered}})
                if (!value->is_null()) page.about.set(key, *value);
            const auto type = response.content_type();
            page.response = fields({{"status", 200}, {"content_type", type.empty() ? "application/octet-stream" : type}, {"headers", kept_headers(response)}, {"revalidated", !answer->refresh.is_null()}});
        }
        if (const auto reader = settings_.readers.find(url_host(page.url));
            reader != settings_.readers.end() && reader->second.discovery_depth && page.response.has("headers")) {
            auto links = retained_links(response.header("link"),page.url);
            if (!links.empty()) page.response.find("headers")->push(json::Array{"link",links});
        }
        found.response = response;
        std::lock_guard lock(mu_);
        read_.emplace(key_of(page), std::move(found));
        return page;
    }
}

// A page that an earlier process of the run received: read from its bytes, and no site is asked.
RunnerPages::Item RunnerPages::read_again(const KeptPage& page) {
    Item found;
    auto& response = found.response;
    response.url = response.final_url = page.url;
    response.status = 200;
    response.body = page.raw;
    response.headers["content-type"] = page.response.str("content_type", "text/html");
    if (given(page.about, "human_browser")) response.headers["content-type"] = page.response.str("content_type") == "text/html" ? "text/html; charset=utf-8" : page.response.str("content_type");
    if (const auto* headers = page.response.find("headers"))
        for (const auto& header : headers->as_array()) response.headers[header.as_array()[0].as_string()] = header.as_array()[1].as_string();
    auto body = response;
    if (given(page.about, "rendered")) {
        body.body = record::unpack(page.about.find("rendered")->str("html"));
        body.headers["content-type"] = "text/html; charset=utf-8";
    }
    std::string run_id;
    const auto parts = url_split(page.url);
    const Scope here{{url_host(page.url)}, {body.content_type()}, {static_cast<int>(parts.port() > 0 ? parts.port() : parts.scheme == "https" ? 443 : 80)}};
    auto options = options_;
    auto watch = spec(page.url, here, 0, run_id);
    watch.sites.front().render_html = false;  // it is in the bytes already
    const auto result = Runner(net_, state_, pacer_, decisions_, options).read(watch, run_id, body);
    if (!result.items.empty()) found.item = page_with_comments(result);
    else if (const auto& refusals = result.receipt.find("refusals")->as_array(); !refusals.empty()) found.refusal = refusals.front();
    else found.refusal = fields({{"reason", "extraction_failed"}, {"detail", "the page gave no text"}});
    return found;
}

int RunnerPages::discovery_depth(const std::string& url) const {
    const auto reader = settings_.readers.find(url_host(url));
    return reader == settings_.readers.end() ? 0 : reader->second.discovery_depth;
}

void RunnerPages::read(KeptPage& page) {
    std::optional<Item> held;
    {
        std::lock_guard lock(mu_);
        if (const auto at = read_.find(key_of(page)); at != read_.end()) {
            held = std::move(at->second);
            read_.erase(at);
        }
    }
    const auto type = browser::essence(held ? held->response.header("content-type") : page.response.str("content_type", "text/html"));
    const auto reader = settings_.readers.find(url_host(page.url));
    const Site* site = reader == settings_.readers.end() ? nullptr : &reader->second;
    const auto* seed = site ? seed_at(*site, page.url) : nullptr;
    if (site) {
        try {
            const auto proceed = [&](const json::Array& rows) {
                if (!seed || !seed->api || !seed->api->public_cursor) return true;
                std::lock_guard lock(mu_);
                auto& walk = api_walks_.try_emplace(seed->url,json::Value::object()).first->second;
                const auto pages = walk.integer("pages")+1;
                walk.set("pages",pages);
                return pages < site->max_pages_per_run && !api_stalled(walk, rows, seed->api->max_stale_pages);
            };
            if (read_rows(*site, settings_, type, page, proceed)) return;
        } catch (const PageRefused&) { throw; }
        catch (const std::exception& e) { throw PageRefused("extraction_failed", refusal_detail(e.what())); }
    }
    if (settings_.feeds.is_object() && !given(page.about, "rendered") && !given(page.about, "human_browser"))
        if (const auto types = texts_of(*settings_.feeds.find("content_types")); std::find(types.begin(), types.end(), type) != types.end()) {
            json::Value feed;
            try { feed = read_feed(page.raw, page.url, type, settings_.feeds); } catch (const std::exception& e) { throw PageRefused("extraction_failed", refusal_detail(e.what())); }
            if (seed && ((seed->kind == "sitemap" && feed.str("format") != "sitemap") ||
                         (seed->kind == "feed" && (feed.str("format") == "sitemap" || feed.str("format") == "json_api"))))
                throw PageRefused("extraction_failed", "source format differs from requested reader");
            page.title = feed_title(feed);
            page.text = feed_text(feed);
            page.language = "und";
            for (const auto& [url, words] : feed_links(feed)) page.links.push_back({url, words, 0});
            page.parsed_as = "source_feed";
            page.parse = std::move(feed);
            if (site) select_leads(*site, page);
            return;
        }
    if (type == "application/json" || type == "text/csv" || (seed && (seed->kind == "feed" || seed->kind == "sitemap")))
        throw PageRefused("content_type_unwanted", "no approved reader for this response");
    const auto found = held ? std::move(*held) : read_again(page);
    if (!found.refusal.is_null()) throw PageRefused("extraction_failed", found.refusal.str("detail", found.refusal.str("reason")));
    if (py_strip(found.item.str("text")).empty()) throw PageRefused("extraction_failed", "the page has no text");
    if (found.item.find("provider_record")->has("document_parse")) {
        const auto type = found.response.header("content-type");
        take_document(page, options_.documents->read({found.response.final_url, type.empty() ? "application/octet-stream" : type, page.raw}, options_.cancelled),
                      found.item.str("language").empty() ? "und" : found.item.str("language"), settings_.documents ? &*settings_.documents : nullptr);
        return;
    }
    read_html(page, found);
    const auto max_links = settings_.extraction.integer("max_links");
    if (site && (site->discovery_depth || (seed && seed->kind == "list")) && max_links > 0 && page.links.size() > static_cast<size_t>(max_links))
        page.links.resize(max_links);
}

void RunnerPages::read_html(KeptPage& page, const Item& found) {
    page.text = found.item.str("text");
    page.title = found.item.str("title").empty() ? page.url : found.item.str("title");
    page.language = found.item.str("language").empty() ? "und" : found.item.str("language");
    const auto& reading = *found.item.find("provider_record")->find("reading");
    const auto& told = *found.item.find("provider_record")->find("language_check");
    if (const auto canonical = reading.str("canonical_url"); !canonical.empty()) page.canonical_url = canonical;
    const auto* rendered = given(page.about, "rendered") ? page.about.find("rendered") : nullptr;
    // Links in the text of the page, without its images.
    std::set<std::string> anchored;
    HtmlDoc doc(rendered ? record::unpack(rendered->str("html")) : decode_body(page.raw, "text/html; charset=" + reading.str("encoding")));
    const auto reader = settings_.readers.find(url_host(page.url));
    const auto* seed = reader == settings_.readers.end() ? nullptr : seed_at(reader->second, page.url);
    std::set<std::string> navigation_links;
    const bool deep = reader!=settings_.readers.end() && reader->second.discovery_depth;
    const bool listing = (seed && seed->kind == "list") || (deep && !seed && archive_path(page.url));
    if (deep) {
        std::string header;
        if (const auto* headers = page.response.find("headers"))
            for (const auto& pair : headers->as_array())
                if (pair.as_array()[0].as_string() == "link") header = pair.as_array()[1].as_string();
        for (const auto& link : published_links(&doc, page.url, header)) {
            if (link.relation == "feed" || link.relation == "sitemap") continue;
            if (link.relation == "canonical") {
                page.canonical_url = link.url;
                continue;
            }
            if (url_origin(link.url) != url_origin(page.url)) continue;
            if (link.relation == "section" || link.relation == "next" || link.relation == "archives")
                navigation_links.insert(link.url);
            page.links.push_back({link.url, "", 0});
        }
    }
    for (const auto& [url, words] : anchors(doc, page.url)) {
        // A list may place links outside the article body selector.
        if (listing && is_authored_http_url(url) && reader->second.allows(url_host(url)))
            page.links.push_back({url, words, 0});
        else
            anchored.insert(url);
    }
    for (const auto& link : reading.find("links")->as_array())
        if (const auto url = url_defrag(link.str("url")); anchored.erase(url))
            page.links.push_back({url, link.str("words"), 0});
    if (reader != settings_.readers.end()) select_leads(reader->second, page, navigation_links);
    json::Array locators, missing;
    json::Value profile_id;
    if (const auto profile = settings_.profiles.find(url_host(page.url)); profile != settings_.profiles.end()) {
        if (settings_.profiles_only && reading.str("selection") == "generic")
            throw PageRefused("locator_drift", "the page has nothing at the body selector of extraction profile " + profile->second.str("site_id") + ", and extraction.recovery is disabled");
        if (reading.str("selection") != "generic") profile_id = profile->second.str("site_id");
        const auto* states = reading.find("fields");
        for (const auto& [ours, theirs] : {std::pair{"body", "body"}, {"title", "title"}, {"author", "byline"}, {"published", "date"}}) {
            const auto status = states ? states->str(ours) : "";
            if (status.empty() || !profile->second.has(ours)) continue;
            locators.push_back(fields({{"field", theirs}, {"status", status}, {"selector", profile->second.str(ours)}}));
            if (status == "missing") missing.push_back(theirs);
        }
    }
    auto more = json::Value::object();
    if (const auto* author = found.item.find("author"); author && author->is_object() && !author->str("name").empty()) more.set("byline", author->str("name"));
    if (const auto date = found.item.str("published_at"); !date.empty()) more.set("date", date);
    if (const auto* comments = found.item.find("comments")) {
        auto rows = *comments;
        for (auto& row : rows.as_array()) row.set("source_sha256", page.sha256);
        more.set("comments", std::move(rows));
    }
    if (const auto at = settings_.readers.find(url_host(page.url)); at != settings_.readers.end() && at->second.media.capture) {
        json::Array pictures;
        for (const auto& pos : find_media(doc, page.url, at->second.media))
            pictures.push_back(fields({{"url", pos.url}, {"kind", pos.kind}, {"source_sha256", page.sha256}, {"ordinal", pos.ordinal}}));
        if (!pictures.empty()) more.set("media_positions", pictures);
    }
    if (more.size()) page.about.set("extracted", more);
    page.parse = fields({{"schema", "chimera.extraction-evidence/1"}, {"source_sha256", page.sha256}, {"source_url", page.url}, {"text_sha256", sha256_hex(page.text)},
                         {"config_digest", settings_.extraction_sha256.empty() ? reading.str("rules_sha256") : settings_.extraction_sha256}, {"parser_revision", "ghimera-native/" + reading.str("schema")}, {"encoding", reading.str("encoding")},
                         {"decode_replacements", reading.integer("undecodable_chars")}, {"selection", reading.str("selection")}, {"profile_id", profile_id}, {"locators", locators},
                         {"missing_fields", missing}, {"declared_language", reading.has("declared_language") ? *reading.find("declared_language") : json::Value()},
                         {"language_confidence", *told.find("confidence")}, {"language_margin", *told.find("margin")}, {"language_sample_chars", told.integer("sample_chars")},
                         {"language_hint_disagrees", told.find("disagrees")->as_bool()},
                         {"raw_markdown_sha256", reading.str("unpruned_sha256", sha256_hex(page.text))}, {"omitted_links", reading.integer("omitted_links")},
                         {"rendered_sha256", rendered ? *rendered->find("html_sha256") : json::Value()}});
    for (const char* cut : {"omitted_text_chars", "omitted_bytes"})
        if (reading.integer(cut)) page.parse.set(cut, reading.integer(cut));
}

void take_document(KeptPage& page, const json::Value& read, const std::string& language, const DocumentRules* rules) {
    page.title = read.str("title");
    page.text = read.str("text");
    page.language = language;
    page.parsed_as = "document_parse";
    page.parse = *read.find("document_parse");
    if (rules) {
        const auto guess = guess_language(page.text, rules->languages);
        page.language = guess.language;
        page.parse.set("config_digest", rules->sha256);
        page.parse.set("language_confidence", guess.confidence);
        page.parse.set("language_margin", guess.margin);
        page.parse.set("language_sample_chars", static_cast<long long>(guess.sample_chars));
    }
    page.about.set("extracted", fields({{"document_layout", *read.find("document_layout")}, {"references", *read.find("references")}}));
    for (const auto& one : read.find("references")->as_array())
        if (const auto url = one.str("target_url"); std::none_of(page.links.begin(), page.links.end(), [&](const auto& held) { return held.url == url; })) page.links.push_back({url, one.str("anchor"), 0});
}

}  // namespace ghn::ai
