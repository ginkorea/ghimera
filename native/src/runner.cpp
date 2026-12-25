#include "runner.hpp"

#include <functional>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <tuple>

#include <malloc.h>

#include "api.hpp"
#include "attended.hpp"
#include "bluesky.hpp"
#include "browser_records.hpp"
#include "copies.hpp"
#include "documents.hpp"
#include "first_alert.hpp"
#include "forum.hpp"
#include "html.hpp"
#include "item.hpp"
#include "index.hpp"
#include "listing.hpp"
#include "naver.hpp"
#include "naver_comments.hpp"
#include "pageviews.hpp"
#include "picture_words.hpp"
#include "publisher.hpp"
#include "publisher_state.hpp"
#include "ranking.hpp"
#include "reading.hpp"
#include "record_json.hpp"
#include "schedule.hpp"
#include "search.hpp"
#include "sitemap.hpp"
#include "record_shapes.hpp"
#include "records.hpp"
#include "sealed_browser.hpp"
#include "sink.hpp"
#include "sse.hpp"
#include "telegram.hpp"
#include "tor.hpp"
#include "run_log.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"
#include "youtube.hpp"

namespace ghn {

namespace {

constexpr double kRobotsRetry = 300.0;  // an unreachable or throttled robots.txt is asked again soon

using Headers = std::vector<std::pair<std::string, std::string>>;

class ApiQuotaUnavailable : public std::exception {};

// A wall seen on a rendered page. The host is already held and the refusal recorded.
class BlockedPage : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct ApiCredential {
    std::string secret;
    Headers headers;
};

std::optional<ApiCredential> api_credential(const ApiRecipe& api) {
    ApiCredential credential;
    if (api.credential_env.empty()) return credential;
    auto secret = read_api_secret(api.credential_env);
    if (!secret) return std::nullopt;
    credential.secret = std::move(*secret);
    credential.headers.emplace_back(api.credential_header, api.credential_prefix + credential.secret);
    return credential;
}

// Python Ghimera's rule, plus how Japanese, Korean and Chinese pages say it.
bool asks_for_javascript(const std::string& body) {
    const auto text = ascii_lower(body);
    for (const char* sign : {"enable javascript", "javascript is required", "javascript is disabled", "requires javascript",
                             "turn on javascript", "javascriptを有効", "javascriptが無効", "자바스크립트를 활성화", "啟用javascript", "启用javascript"})
        if (text.find(sign) != std::string::npos) return true;
    return false;
}

bool renders(const Site& site, const Response& response) {
    return site.render_html && response.content_type() == "text/html" &&
           (!site.render_when_needed || asks_for_javascript(response.body));
}

bool kept_by(const Selection& keep, const std::string& language, const std::string& text) {
    if (!keep.languages.empty()) {
        // A page whose language nothing could tell is kept: losing a site silently is worse than a stray page.
        const auto primary = ascii_lower(split(language, '-')[0]);
        if (!primary.empty() && primary != "und" &&
            std::find(keep.languages.begin(), keep.languages.end(), primary) == keep.languages.end()) return false;
    }
    if (keep.keywords.empty()) return true;
    const auto words = ascii_lower(text);
    return std::any_of(keep.keywords.begin(), keep.keywords.end(),
                       [&](const auto& word) { return words.find(ascii_lower(word)) != std::string::npos; });
}

bool link_admitted(const Site& site, const std::string& url) {
    const auto parts = url_split(url);
    if ((parts.scheme != "http" && parts.scheme != "https") || parts.netloc.find('@') != std::string::npos ||
        !site.allows(url_host(url))) return false;
    return std::none_of(site.stop.begin(), site.stop.end(), [&](const auto& p) { return Regex(p).search(url).has_value(); });
}

std::string trim300(const std::string& s) { return py_prefix(s, 300); }

bool owns_host(const Site& site, const std::string& host) {
    return site.allows(host) || std::any_of(site.seeds.begin(), site.seeds.end(), [&](const Seed& seed) {
        return url_host(seed.url) == host;
    });
}

std::string grounding_trigger(const Site& site, std::span<const json::Value> refusals) {
    for (const auto& refusal : refusals) {
        if (!owns_host(site, refusal.str("host"))) continue;
        const auto reason = refusal.str("reason");
        const auto detail = refusal.str("detail");
        if (reason == "blocked" || reason == "fetch_failed" || reason == "throttled" ||
            ((reason == "item_unavailable" || reason == "list_unavailable") &&
             detail != "HTTP 404" && detail != "HTTP 410"))
            return trim300(reason + ": " + detail);
    }
    return {};
}

}  // namespace

bool seed_kind_native(const std::string& kind) {
    return kind == "list" || kind == "feed" || kind == "sitemap" || kind == "item" || kind == "records" || kind == "index" ||
           kind == "api" || kind == "youtube_atom" || kind == "jetstream" || kind == "telegram" ||
           kind == "naver_search" || kind == "naver_rss" || kind == "naver_section" || kind == "first_alert" ||
           kind == "ranked_html" || kind == "search" || kind == "json";
}

std::string item_key(const Site& site, const std::string& url) {
    if (!site.item_id_pattern.empty()) {
        Regex re(site.item_id_pattern);
        if (auto m = re.search(url)) {
            auto id = m->named("id");
            if (id && !id->empty()) return site.site_id + ":" + *id;
        }
    }
    return site.site_id + ":" + canonical_url(url);
}

std::string item_identity(const Spec& spec, const std::string& key) {
    return spec.record_source + "." + spec.watch_id + "." + sha256_hex(spec.watch_id + "\n" + key).substr(0, 32);
}

std::string content_digest(const std::string& title, const std::string& published_at, const std::string& body) {
    return sha256_hex(collapse(title) + "\n" + published_at + "\n" + collapse(body));
}

namespace {
json::Value event_fields(const EventRecord& event) {
    auto fields = json::Value::object();
    if (event.start) fields.set("start", event.start->iso);
    if (event.end) fields.set("end", event.end->iso);
    if (!event.organiser.empty()) fields.set("organiser", event.organiser);
    return fields;
}

std::string observed_content_digest(const std::string& title, const std::string& published, const std::string& body,
                                    const json::Value& links, const json::Value& event) {
    auto digest = content_digest(title, published, body);
    if (links.size()) digest = sha256_hex(digest + "\n" + json::dump(links));
    if (event.size()) digest = sha256_hex(digest + "\n" + canonical_bytes(event));
    return digest;
}

std::string page_item_key(const Spec& spec, const Site& site, const std::string& listed) {
    const auto url = spec.duplicates ? without_tracking(listed, *spec.duplicates) : listed;
    return spec.publisher_articles ? publisher_item_key(site, url) : item_key(site, url);
}

std::string publication_discovery_scope(const Spec& spec) {
    return (spec.publisher_articles ? "publisher_discovery:" : "watch_discovery_date:") + spec.watch_id;
}

bool direct_response(const Response& response, const std::string& requested_url) {
    return response.final_url == requested_url && response.hops.empty();
}

std::string http_validator_binding(const std::string& url, const std::string& etag,
                                   const std::string& modified, const std::string& observation) {
    if (etag.empty() && modified.empty()) return {};
    return sha256_hex(canonical_bytes(json::Array{url, etag, modified, sha256_hex(observation)}));
}

bool plain_article_source(const Spec& spec) {
    return !spec.publisher_articles &&
        (spec.record_source == "outlet_fetch" || spec.record_source == "official_media" || spec.record_source == "web_news");
}

std::string article_validator_binding(const std::string& url, const SeenItem& item) {
    // A cached response cannot attest link evidence extracted under a previous policy.
    return http_validator_binding(url, item.etag, item.last_modified, "article-link-evidence/1:" + item.content_sha256);
}

std::string discord_page_revision(const Spec& spec) {
    return "discord-page:" + spec.digest + ":";
}

std::string discord_page_links(const Spec& spec) {
    return "discord_page_links:" + spec.watch_id;
}

std::string discord_validator_scope(const Spec& spec) {
    return "discord_public_validator:" + spec.watch_id;
}

bool discord_has_validator(State& state, const Spec& spec, const std::string& key,
                           const std::string& url, const SeenItem& known) {
    const auto binding = http_validator_binding(url, known.etag, known.last_modified, known.content_sha256);
    return !binding.empty() && state.control_get(discord_validator_scope(spec), key) == binding;
}

void save_discord_validator(State& state, const Spec& spec, const std::string& key,
                            const Response& response, const std::string& observation) {
    const auto scope = discord_validator_scope(spec);
    const auto binding = direct_response(response, response.url) ?
        http_validator_binding(response.url, response.header("etag"), response.header("last-modified"), observation) : "";
    if (binding.empty()) state.control_erase(scope, key);
    else state.control_set(scope, key, binding);
}

std::optional<long long> page_number(const std::string& url) {
    static const Regex re("(\\d+)(?:\\.[A-Za-z]+)?/?$");
    auto m = re.search(url_split(url).path);
    if (!m) return std::nullopt;
    try {
        return std::stoll(m->group(1));
    } catch (...) {
        return std::nullopt;
    }
}

struct PageNumber {
    std::optional<long long> value;
    bool valid = true;
};

PageNumber query_page_number(const std::string& url, const std::string& parameter) {
    PageNumber number;
    for (const auto& field : split(url_split(url).query, '&')) {
        const auto separator = field.find('=');
        if (field.substr(0, separator) != parameter) continue;
        if (number.value || separator == std::string::npos) return {{}, false};
        const auto digits = std::string_view(field).substr(separator + 1);
        if (digits.empty() || digits.find_first_not_of("0123456789") != digits.npos) return {{}, false};
        long long parsed = 0;
        if (std::from_chars(digits.data(), digits.data() + digits.size(), parsed).ec != std::errc{})
            return {{}, false};
        number.value = parsed;
    }
    return number;
}
}  // namespace

std::string next_page(const std::string& current, const std::vector<std::string>& links, const std::string& order,
                      const std::string& query_parameter) {
    const auto position = [&](const std::string& url) {
        return query_parameter.empty() ? PageNumber{page_number(url)} : query_page_number(url, query_parameter);
    };
    const auto current_page = position(current);
    if (!current_page.valid) return "";
    const auto here = current_page.value;
    std::vector<std::pair<long long, std::string>> numbered;
    for (const auto& l : links)
        if (auto n = position(l).value) numbered.emplace_back(*n, l);
    if (order == "ascending") {
        long long start = here ? *here : 0;
        std::optional<std::pair<long long, std::string>> best;
        for (const auto& p : numbered)
            if (p.first > start && (!best || p < *best)) best = p;
        return best ? best->second : "";
    }
    std::optional<std::pair<long long, std::string>> best;
    for (const auto& p : numbered)
        if ((!here || p.first < *here) && (!best || p > *best)) best = p;
    return best ? best->second : "";
}

struct RobotsCache::Entry {
    RobotsRules rules = RobotsRules::allow_all();
    std::string status;  // read | absent | refused | wait
    std::string note;    // why it is not "read", when there is something to say
    double read_at = 0;
};

struct Runner::Got {
    bool ok = false;
    Response response;
    std::shared_ptr<RobotsEntry> robots;
    Gate gate;
    bool overridden = false;  // a robots rule was passed under the recorded decision
    bool declared_ua = false;
};

// How robots rules were treated, and why: the item's provenance label and its reason.
std::pair<std::string, std::string> Runner::robots_record(const Site& site, const Got& got) {
    if (got.gate.api_terms) return {"api_terms", ""};
    if (site.robots.mode == "override")
        return {got.gate.override_label.empty() ? recipe_override_label(site.robots.decided_by) : got.gate.override_label,
                site.robots.reason};
    if (got.overridden) return {got.gate.override_label, got.gate.override_reason};
    return {"allowed", ""};
}

struct Runner::GroundedPage {
    std::string site_id;
    std::string query;
    std::string citation_url;
    std::string provider;
};

struct Runner::RenderedPage {
    std::string html;
    json::Value evidence;
};

struct Runner::Run {
    struct JetstreamPreflight {
        std::mutex mu;
        bool accepted = false;
    };

    struct WorkerCalls {
        int answered = 0, failed = 0;
        double wait_seconds = 0, occupied_seconds = 0;
    };

    struct PublisherPhase {
        const char* kind;
        int limit;
        std::atomic<int> used{0};
        std::mutex mu;
        std::map<std::string, int> allowance;
        int promised = 0;
        std::string first_site, last_site;
        bool finished = false, deferred = false;

        PublisherPhase(const char* name, int maximum) : kind(name), limit(maximum) {}
        bool capped() const { return limit && used.load() >= limit; }
        json::Value checkpoint(const std::string& run_id, int attempts) const {
            auto value = json::Value::object();
            value.set("run_id", run_id);
            value.set("used", attempts);
            value.set("first_site", first_site);
            value.set("last_site", last_site);
            value.set("finished", finished);
            value.set("deferred", deferred);
            return value;
        }
    };

    const Spec& spec;
    std::string run_id, egress;
    std::mutex mu;
    std::map<std::string, json::Value> hosts;  // host -> HostReport
    std::vector<json::Value> refusals;
    json::Array media_pending;
    std::vector<json::Value> items;
    std::vector<RawBody> raw;
    int list_pages = 0, candidates = 0, skipped_known = 0, unchanged = 0;
    std::map<std::string, std::map<std::string, int>> sites;
    json::Value ranked_charts = json::Value::object();
    std::map<std::string, WorkerCalls> worker_calls;
    std::map<std::pair<std::string, std::string>, JetstreamPreflight> jetstream_preflights;
    std::map<std::string, int> overridden;
    std::map<std::string, int> conversations;  // posts read, conversations, post items
    int emitted_new = 0, emitted_changed = 0;
    std::string newest;
    std::mutex flush_mu;
    std::mutex youtube_channel_mu;
    std::mutex naver_budget_mu;
    std::mutex copies_mu;  // held from the look for a main copy until the page is kept as one
    std::optional<CopyIndex> copies;
    int naver_attempts = -1;
    SearchUse search_use;
    std::set<std::string> undecided;  // hosts already named in the refusals as waiting for a decision
    struct ReferenceUse {
        std::set<std::string> parents;
        int queued = 0;
    };
    std::map<std::string, ReferenceUse> references;  // by site
    std::unique_ptr<RunLog> log;  // with --records
    BrowserLog* browser_log = nullptr;
    PublisherPhase discovery, articles;
    bool publisher_delivery_deferred = false;

    explicit Run(const Spec& s) : spec(s),
        discovery("publisher_discovery_run", s.publisher_articles && s.publisher_limits ? s.publisher_limits->max_discovery_requests : 0),
        articles("publisher_article_run", s.publisher_articles && s.publisher_limits ? s.publisher_limits->max_articles : 0) {}

    json::Value& host(const std::string& name) {
        auto it = hosts.find(name);
        if (it == hosts.end()) {
            json::Value h = json::Value::object();
            h.set("host", name);
            for (const char* k : {"requests", "not_modified", "throttled", "errors"}) h.set(k, 0);
            h.set("blocked", "");
            h.set("capped", false);
            h.set("last_status", 0);
            it = hosts.emplace(name, h).first;
        }
        return it->second;
    }
    void add(const std::string& name, const char* field, int n = 1) {
        std::lock_guard<std::mutex> g(mu);
        json::Value& h = host(name);
        h.set(field, json::Value(static_cast<long long>(h.integer(field) + n)));
    }
    void put(const std::string& name, const char* field, json::Value v) {
        std::lock_guard<std::mutex> g(mu);
        host(name).set(field, std::move(v));
    }
    void refuse(const std::string& url, const std::string& reason, const std::string& detail = "") {
        json::Value r = json::Value::object();
        r.set("url", url);
        r.set("host", url_host(url));
        r.set("reason", reason);
        r.set("detail", trim300(detail));
        if (log) log->refused(url, reason, detail);
        std::lock_guard<std::mutex> g(mu);
        refusals.push_back(r);
    }
    void await_decision(const std::string& url, const std::string& detail) {
        {
            std::lock_guard<std::mutex> g(mu);
            if (!undecided.insert(url_host(url)).second) return;
        }
        refuse(url, "terms_undecided", detail);
    }
    void count(const Site& site, const std::string& key, int n = 1) {
        std::lock_guard<std::mutex> g(mu);
        sites[site.site_id][key] += n;
    }
    JetstreamPreflight& jetstream_preflight(const std::string& url, const std::string& decision) {
        std::lock_guard<std::mutex> g(mu);
        return jetstream_preflights[{url, decision}];
    }
    json::Value call_worker(Worker& worker, const std::string& op, json::Value args, double timeout,
                            const std::function<bool()>& cancelled,
                            const std::function<bool(const std::string&)>& authorize = {},
                            const Worker::Resource& resource = {}) {
        Worker::Timing timing;
        const auto record = [&](bool answered) {
            std::lock_guard<std::mutex> lock(mu);
            auto& calls = worker_calls[op];
            if (answered) ++calls.answered;
            else ++calls.failed;
            calls.wait_seconds += timing.wait_seconds;
            calls.occupied_seconds += timing.occupied_seconds;
        };
        json::Value answer;
        try {
            answer = worker.call(op, std::move(args), timeout, cancelled, authorize, resource, &timing);
        } catch (...) {
            record(false);
            throw;
        }
        record(true);
        return answer;
    }
};

bool Runner::reserve_publisher_request(Run& run, const Site& site, bool discovery) {
    auto& phase = discovery ? run.discovery : run.articles;
    if (!phase.limit) return true;
    std::lock_guard<std::mutex> guard(phase.mu);
    auto& allowance = phase.allowance.at(site.site_id);
    if (!allowance) {
        phase.deferred = true;
        return false;
    }
    const int next = phase.used.load() + 1;
    phase.last_site = site.site_id;
    if (options_.resumable_run)
        state_.control_set(phase.kind, run.spec.watch_id, json::dump(phase.checkpoint(run.run_id, next)));
    phase.used.store(next);
    --allowance;
    --phase.promised;
    return true;
}

static void checkpoint_publisher_comment_budget(State& state, const std::string& scope, const std::string& site,
                                                const std::string& run_id, int used) {
    auto budget = json::Value::object();
    budget.set("run_id", run_id);
    budget.set("used", used);
    state.control_set(scope, site, json::dump(budget));
}

Runner::Runner(Transport& transport, State& state, Pacer& pacer, const Decisions& decisions, RunnerOptions options)
    : transport_(transport), state_(state), pacer_(pacer), decisions_(decisions), options_(std::move(options)),
      robots_cache_(options_.robots ? options_.robots : std::make_shared<RobotsCache>()),
      pages_(options_.pages ? options_.pages : std::make_shared<PageReader>()) {}

// ── fetch with the terms gate, pace, robots and blocks ──

// From an onion site to the open web, or back, a redirect names one visitor to both.
static bool network_change_allowed(const Site& site, const std::string& from, const std::string& to) {
    return site.tor.cross_network_redirects || ends_with(url_host(from), ".onion") == ends_with(url_host(to), ".onion");
}

static bool wikimedia_watch(const Site& site) {
    return site.first_alert && (site.first_alert->pageviews || site.first_alert->wikimedia_edits);
}

Runner::RobotsEntry Runner::robots_for(Run& run, const Site& site, const std::string& url, const Gate& gate, bool cited,
                                      const std::function<double()>& resource_time) {
    Url u = url_split(url);
    const std::string origin = u.scheme + "://" + u.netloc;
    // Sites that read robots.txt under another name, or judge a refusal otherwise, keep their own reading of it.
    auto held_as = origin;
    if (site.robots.name != "ghimera") held_as += "\n" + ascii_lower(site.robots.name);
    if (site.robots.closed_when_refused) held_as += "\nclosed";
    std::shared_ptr<std::mutex> lock;
    RobotsCache& cache = *robots_cache_;
    {
        std::lock_guard<std::mutex> g(cache.mu);
        auto& l = cache.locks[held_as];
        if (!l) l = std::make_shared<std::mutex>();
        lock = l;
    }
    std::lock_guard<std::mutex> per_origin(*lock);  // one robots read per origin at a time (kit fix)
    {
        std::lock_guard<std::mutex> g(cache.mu);
        auto it = cache.entries.find(held_as);
        if (it != cache.entries.end()) {
            double age = pacer_.now() - it->second->read_at;
            double ttl = it->second->status == "wait" ? kRobotsRetry : site.robots.cache_seconds;
            if (age < ttl) return *it->second;
        }
    }
    Response r;
    auto entry = std::make_shared<RobotsEntry>();
    const auto wiki_robots_cap = wikimedia_watch(site) ? 512 * 1024 : 0;
    bool got = paced(run, site, origin + "/robots.txt", {}, r, true, gate, cited, nullptr, nullptr, wiki_robots_cap,
                     nullptr, nullptr, resource_time);
    if (!got || (wiki_robots_cap && r.truncated)) {
        entry->rules = RobotsRules::deny_all();
        entry->status = "wait";  // unreachable or throttled: wait, never "no robots" (kit fix)
    } else if (redirect_status(r.status) && !r.header("location").empty()) {
        entry->rules = RobotsRules::deny_all();
        entry->status = "wait";
        entry->note = "robots.txt moved to " + url_join(r.final_url, r.header("location")) + ", which this site may not ask";
    } else if (r.status >= 500) {
        entry->rules = RobotsRules::deny_all();
        entry->status = "wait";
    } else if (site.robots.closed_when_refused && (r.status == 401 || r.status == 403)) {
        entry->rules = RobotsRules::deny_all();
        entry->status = "refused";
        entry->note = "robots.txt answered HTTP " + std::to_string(r.status) + ", and this site then counts as closed";
    } else if (r.status >= 400 || r.content_type() == "text/html") {
        entry->rules = RobotsRules::allow_all();
        entry->status = "absent";  // RFC 9309 §2.3.1.3
    } else {
        entry->rules = RobotsRules::parse(utf8_sanitize(r.body), site.robots.name);
        entry->status = "read";
    }
    entry->read_at = pacer_.now();
    if (resource_time && (resource_time() <= 0 || (options_.cancelled && options_.cancelled()))) return *entry;
    std::lock_guard<std::mutex> g(cache.mu);
    cache.entries[held_as] = entry;
    return *entry;
}

static Pace pace_under(const Site& site, const Spec& spec, const Gate& gate) {
    Pace pace = site.pace.value_or(spec.pace);
    if (gate.decision && gate.decision->max_rate > 0) {  // the decision's per-host ceiling
        pace.min_delay = std::max(pace.min_delay, 1.0 / gate.decision->max_rate);
        pace.max_delay = std::max(pace.max_delay, pace.min_delay);
    }
    if (gate.crawl_delay > 0) {
        pace.min_delay = std::max(pace.min_delay, std::min(gate.crawl_delay, 3600.0));
        pace.max_delay = std::max(pace.max_delay, pace.min_delay);
    }
    return pace;
}

// A login, a paywall or a human check is the person's to pass, in their browser. Here it is only recorded.
static Response walled(const std::string& url, const std::string& barrier) {
    Response response;
    response.url = response.final_url = url;
    response.status = 403;
    response.headers["x-ghimera-barrier"] = barrier;
    return response;
}

// One page through the browser a person keeps open, with this collector's own driver. Under
// [human_browser.navigation] every address the tab's page is about to contact is asked about here first.
Response Runner::own_browser_page(Run& run, const Site& site, const std::string& url) {
    struct Admission : BrowserAdmission {
        Runner& runner;
        Run& run;
        const Site& site;
        std::string asked;
        std::optional<Pacer::Slot> slot;
        Admission(Runner& r, Run& u, const Site& s, std::string first) : runner(r), run(u), site(s), asked(url_host(first)) {}
        void yield() override { slot.reset(); }
        void admit(const std::string& target, bool redirect, double seconds) override {
            slot.reset();
            const auto host = url_host(target);
            const auto refuse = [&](const char* code, const std::string& why) { throw GhimeraRefused(code, host + ": " + why); };
            if (!owns_host(site, host) || !port_allowed(site, target)) refuse("out_of_scope", "not one of the site's hosts and ports");
            if (redirect && std::any_of(site.stop.begin(), site.stop.end(), [&](const auto& p) { return Regex(p).search(target).has_value(); }))
                refuse("out_of_scope", "the redirect matches a site stop rule");
            auto gate = runner.decisions_.gate(run.spec.record_source, host, site.terms_decision);
            if (!gate.ok) refuse("out_of_scope", gate.code + " " + gate.detail);
            if (!runner.options_.allow_robots_override) gate.robots_override = false;
            if (!gate.api_terms) {
                const auto robots = runner.robots_for(run, site, target, gate, false);
                if (site.robots.crawl_delay) gate.crawl_delay = robots.rules.crawl_delay();
                if (site.robots.mode == "honor" && !gate.robots_override && !robots.rules.allowed(target))
                    refuse("robots_disallowed", robots.note.empty() ? "robots " + robots.status : robots.note);
            }
            if (auto* log = run.browser_log) log->browser_move(target, runner.options_.attended->policy());
            const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
            const auto late = [&] { return std::chrono::steady_clock::now() >= until; };
            try {
                slot.emplace(runner.pacer_, host, pace_under(site, run.spec, gate), [&] { return late() || (runner.options_.cancelled && runner.options_.cancelled()); });
            } catch (const HostUnavailable& e) {
                if (late()) refuse("fetch_failed", "its turn did not come within human_browser.navigation.admission_timeout_seconds");
                if (host == asked) throw;
                refuse("fetch_failed", e.reason());
            }
            run.add(host, "requests");
        }
    } admission(*this, run, site, url);
    auto& browser = *options_.attended;
    const auto began = std::chrono::steady_clock::now();
    const auto took = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
    const auto scope = [&](const std::string& target) { return owns_host(site, url_host(target)) && port_allowed(site, target); };
    try {
        auto seen = browser.capture(url, run.spec.max_body_bytes, run.spec.timeout_seconds, scope, &admission, options_.cancelled);
        if (run.browser_log) run.browser_log->seen_in_browser(url, seen, took());
        Response response;
        response.url = url;
        response.final_url = seen.evidence.str("final_url");
        response.status = 200;
        response.headers["content-type"] = seen.content_type == "text/html" ? "text/html; charset=utf-8" : seen.content_type;
        response.body = std::move(seen.body);
        response.bytes = response.body.size();
        response.elapsed = took();
        auto kept = json::Value::object();
        for (const char* key : {"acquisition", "dom_sha256", "file_sha256", "session_id", "policy_digest", "browser_version", "driver_version", "capture_id", "route_verification"})
            if (const auto* value = seen.evidence.find(key)) kept.set(key, *value);
        kept.set("route", seen.evidence.str("declared_route"));
        kept.set("evidence_sha256", sha256_hex(canonical_bytes(seen.evidence)));
        response.browser_evidence = json::dump(kept);
        return response;
    } catch (const CaptureRefused& e) {
        if (run.browser_log) run.browser_log->browser_refused(url, e, took());
        if (e.stopped) throw FetchInterrupted();
        if (browser::is_barrier(e.code())) return walled(url, e.code());
        throw;
    }
}

// The same through the Python worker. What comes back is the page as that browser
// shows it, so there are no HTTP headers to keep; the evidence says so.
Response Runner::attended_page(Run& run, Worker& worker, const std::string& url, double timeout,
                               const std::function<bool()>& cancelled) {
    auto args = json::Value::object();
    args.set("url", url);
    args.set("timeout_seconds", timeout);
    json::Value answer;
    try {
        answer = run.call_worker(worker, "attended_page", std::move(args), timeout + 15, cancelled);
    } catch (const std::exception& e) {
        throw FetchError(std::string("guard: the attended browser gave no page: ") + e.what());
    }
    Response response;
    response.url = url;
    response.final_url = answer.str("final_url");
    response.status = 200;
    if (const auto barrier = answer.str("barrier"); !barrier.empty()) {
        return walled(url, barrier);
    }
    response.body = answer.str("html");
    response.bytes = response.body.size();
    response.headers["content-type"] = "text/html; charset=utf-8";
    const auto* evidence = answer.find("evidence");
    if (response.body.empty() || response.final_url.empty() || !evidence || !evidence->is_object() ||
        evidence->str("dom_sha256") != sha256_hex(response.body))
        throw FetchError("guard: the attended browser's page does not match its evidence");
    response.browser_evidence = json::dump(*evidence);
    return response;
}

bool Runner::paced(Run& run, const Site& site, const std::string& url, const Headers& headers, Response& out,
                   bool robots_txt, const Gate& gate, bool public_scope, const RobotsRules* redirect_rules,
                   std::FILE* output, long long media_cap, const Seed* api_seed, ResponseBodySink* body_sink,
                   const std::function<double()>& resource_time) {
    const Spec& spec = run.spec;
    const auto& report_url = api_seed ? api_seed->url : url;
    std::string host = url_host(url);
    std::string reason = pacer_.available(host);
    if (browser::is_barrier(reason) && site.attended_browser && options_.attended && options_.attended->cleared(host)) {
        pacer_.release(host);  // the person says that they have dealt with it
        reason.clear();
    }
    if (!reason.empty()) {
        run.put(host, "blocked", reason);
        run.refuse(report_url, "blocked", "host held blocked: " + reason);
        return false;
    }
    const Pace pace = pace_under(site, spec, gate);
    FetchRequest req;
    if (site.via_tor) {
        if (options_.tor_proxy.empty()) {
            run.refuse(report_url, "tor_unavailable", "the site is read through Tor and this collector has no --tor-proxy");
            return false;
        }
        req.proxy = options_.tor_proxy;
        req.isolation = "ghimera-" + sha256_hex(spec.watch_id + "/" + site.site_id).substr(0, 24);
        req.tor_check = site.tor.check_address;
        req.connect_timeout = site.tor.connect_timeout;
    }
    if (!robots_txt && !api_seed)
        for (const auto& header : site.session_headers) {
            if (std::find(header.hosts.begin(), header.hosts.end(), host) == header.hosts.end() ||
                (url_split(url).scheme != "https" && !header.allow_http)) continue;
            auto secret = read_api_secret(header.env);
            if (!secret) {
                run.refuse(report_url, "session_unavailable", "environment variable " + header.env + " is not set");
                return false;
            }
            req.credentials.push_back({header.name, std::move(*secret), header.path_prefixes});
        }
    const bool attended = site.attended_browser && !robots_txt && !output && !body_sink;
    if (attended && !options_.attended && (!options_.worker || !options_.worker->supports("attended_page"))) {
        run.refuse(report_url, "attended_browser_unavailable", "no browser that a person keeps open is attached");
        return false;
    }
    if (attended && site.via_tor != (options_.attended && options_.attended->through_tor())) {
        run.refuse(report_url, "tor_unavailable", site.via_tor ? "the person's browser is not one that proves to go through Tor (--attended-browser, declared_route = \"tor\")"
                                                               : "the person's browser goes through Tor and the site does not say route = \"tor\"");
        return false;
    }
    const bool checked = attended && options_.attended && options_.attended->guarded();  // each move takes its own place in the line
    const bool original = options_.response_only && !robots_txt;
    req.url = url;
    req.headers = headers;
    if (!api_seed && site.allows(host)) req.cookies = site.cookies;
    req.timeout = spec.timeout_seconds;
    req.max_bytes = output ? media_cap : (media_cap > 0 ? std::min(media_cap, spec.max_body_bytes) : spec.max_body_bytes);
    req.output = output;
    req.body_sink = body_sink;
    if (body_sink) req.event_stream = body_sink->window();
    req.max_redirects = spec.max_redirects;
    req.max_header_bytes = spec.max_header_bytes;
    req.user_agent = site.user_agent;
    // Site stop rules need the destination at the runner's per-hop decision point.
    req.follow_redirects = spec.record_source != "discord" && !api_seed && (robots_txt ||
        (!original && !options_.watch_request_max_items && !output && !body_sink && !spec.publisher_articles &&
         !site.naver && !site.first_alert && !site.render_html && !site.elsewhere && site.stop.empty() && spec.record_source != "web_ranking"));
    req.keep_header_list = original || (site.render_html && !robots_txt);
    req.record = !original && !api_seed && !site.first_alert;
    req.profile = spec.impersonation_profile;
    req.accept_language = spec.accept_language;
    req.declared_ua = spec.record_source == "discord" || (gate.decision && gate.decision->ua == "declared") || wikimedia_watch(site) ||
                      (site.first_alert && site.first_alert->movement);
    req.request_time = options_.request_time;
    req.cancelled = options_.interrupt_fetch;
    auto cancelled = options_.cancelled;
    if (resource_time) {
        req.request_time = [&] {
            const auto left = resource_time();
            return left <= 0 || !options_.request_time ? left : std::min(left, options_.request_time());
        };
        cancelled = [&] { return resource_time() <= 0 || (options_.cancelled && options_.cancelled()); };
    }
    double api_attempt_at = 0;
    std::function<void()> reserve;
    if (api_seed) {
        reserve = [&] {
            api_attempt_at = pacer_.now();
            if (!reserve_api_units(state_, *api_seed->api, api_attempt_at)) throw ApiQuotaUnavailable();
        };
    }
    if (public_scope || !options_.page_namespace.empty()) {
        auto initial = url_split(url);
        const bool anywhere = site.elsewhere && robots_txt;
        req.allow_redirect = [this, &run, anywhere, initial = std::move(initial), host, public_scope, redirect_rules](const std::string& target) {
            // A new origin must enter through its own pacing, terms and robots checks.
            const auto redirected = url_split(target);
            if (anywhere) {
                // A robots.txt may move, but only to a host that may be contacted at all.
                if (redirected.scheme != "https" && redirected.scheme != initial.scheme) return false;
                const bool decided = decisions_.gate(run.spec.record_source, redirected.hostname()).ok;
                if (!decided) run.await_decision(target, "waiting for a decision; robots.txt of " + host + " leads here");
                return decided;
            }
            if (public_scope)
                return redirected.scheme == initial.scheme && public_http_host(target) == host &&
                       (!redirect_rules || redirect_rules->allowed(target));
            return redirected.hostname() == host && (initial.scheme != "https" || redirected.scheme == "https");
        };
    }
    // Curl may move on by itself only where nothing new has to be asked: a page within its own origin,
    // or robots.txt to a host this site may ask. Any other redirect comes back to get(), uncontacted.
    if (robots_txt) {
        req.follow_to = [&](const std::string& target) {
            const auto to = url_host(target);
            if (!is_http_url(target) || !port_allowed(site, target) || !network_change_allowed(site, url, target)) return false;
            return to == host || (owns_host(site, to) && decisions_.gate(spec.record_source, to, site.terms_decision).ok);
        };
    } else if (site.tor.fresh_circuit) {
        req.follow_to = [](const std::string&) { return false; };
    } else if (!public_scope) {
        req.follow_to = [redirect_rules, from = url_split(url)](const std::string& target) {
            const auto to = url_split(target);
            return to.scheme == from.scheme && to.netloc == from.netloc && (!redirect_rules || redirect_rules->allowed(target));
        };
    }
    const char* route = attended ? "attended_browser" : site.via_tor ? "tor" : "http";
    for (int attempt = 0; attempt <= pace.max_retries; ++attempt) {
        Response response;
        try {
            if (run.log) run.log->check_open();
            if (cancelled && cancelled()) {
                run.refuse(report_url, "acquisition_stopped");
                return false;
            }
            if (site.tor.fresh_circuit) {
                std::random_device entropy;
                req.isolation = "ghimera-" + sha256_hex(std::to_string(entropy()) + "." + std::to_string(entropy()) + "." +
                                                        std::to_string(entropy()) + "." + std::to_string(entropy())).substr(0, 32);
            }
            std::optional<Pacer::Slot> slot;
            if (!checked) slot.emplace(pacer_, host, pace, cancelled, reserve);
            response = !attended ? transport_.get(req)
                       : options_.attended ? own_browser_page(run, site, url)
                                           : attended_page(run, *options_.worker, url, spec.timeout_seconds, options_.cancelled);
            if (run.log && !(attended && options_.attended))
                run.log->fetched(report_url, route, response.status, static_cast<long long>(std::max<uint64_t>(response.bytes, response.body.size())), response.elapsed);
            if (api_seed && hold_exhausted_api(state_, *api_seed->api, response.status, response.body, api_attempt_at)) {
                run.add(host, "requests");
                run.put(host, "last_status", response.status);
                run.refuse(report_url, "api_quota_deferred", "provider reported its daily quota exhausted");
                return false;
            }
        } catch (const ApiQuotaUnavailable&) {
            run.refuse(report_url, "api_quota_deferred", "quota reserved or exhausted for this day");
            return false;
        } catch (const HostUnavailable& u) {
            if (u.reason() == "hourly_cap") {
                run.put(host, "capped", true);
                run.refuse(report_url, "hourly_cap", std::to_string(pace.hourly_cap) + " requests in the last hour");
            } else if (u.reason() == "acquisition_stopped") {
                run.refuse(report_url, u.reason());
            } else if (starts_with(u.reason(), "deferred")) {
                run.refuse(report_url, "deferred", u.reason());
            } else {
                run.put(host, "blocked", u.reason());
                run.refuse(report_url, "blocked", u.reason());
            }
            return false;
        } catch (const GhimeraRefused& e) {
            if (!checked) run.add(host, "requests");
            run.add(host, "errors");
            run.refuse(report_url, e.code(), e.detail());
            return false;
        } catch (const FetchInterrupted& e) {
            run.add(host, "requests");
            if (run.log) run.log->failed(report_url, route, e.what());
            run.refuse(report_url, "acquisition_stopped");
            return false;
        } catch (const FetchError& e) {
            run.add(host, "requests");
            run.add(host, "errors");
            if (run.log) run.log->failed(report_url, route, api_seed ? "API transport failed" : e.what());
            if (attempt < pace.max_retries && !starts_with(e.what(), "guard")) {
                pacer_.failed(host, pace, attempt);
                continue;
            }
            run.refuse(report_url, starts_with(e.what(), "tor:") ? "tor_unavailable" : "fetch_failed",
                       api_seed ? "API transport failed" : e.what());
            return false;
        }
        if (!checked) run.add(host, "requests");
        run.put(host, "last_status", response.status);
        std::string final_host = url_host(response.final_url);
        if (final_host != host && !site.allows(final_host) && !robots_txt) {
            run.refuse(report_url, "out_of_scope", api_seed ? "API scope changed" : "redirected to " + response.final_url);
            return false;
        }
        if (std::find(pace.throttle_statuses.begin(), pace.throttle_statuses.end(), response.status) != pace.throttle_statuses.end()) {
            double waited = pacer_.throttled(host, pace, attempt, response.header("retry-after"));
            run.add(host, "throttled");
            if (attempt < pace.max_retries) continue;
            run.refuse(report_url, "throttled", "HTTP " + std::to_string(response.status) + "; cooled " + std::to_string(static_cast<long>(waited)) + "s");
            if (!original) return false;
            out = std::move(response);
            return true;
        }
        std::string barrier = pages_->barrier(response.content_type(), response.body);
        if (attended && !response.header("x-ghimera-barrier").empty()) barrier = response.header("x-ghimera-barrier");
        if (robots_txt && barrier.empty() && response.status >= 400 && response.status < 500) {
            out = std::move(response);
            return true;
        }
        int st = response.status;
        if (st == 401 && barrier.empty() && site.naver && site.naver->kind == "cafe" &&
            response.content_type() == "application/json" &&
            starts_with(url, site.naver->article_url.substr(0, site.naver->article_url.find('{')))) {
            // A public Café lookup may return an article-specific members-only result.
            out = std::move(response);
            return true;
        }
        if ((!api_seed && (st == 401 || st == 403)) || st == 407 || st == 451 || !barrier.empty()) {
            std::string why = !barrier.empty() ? barrier : "http_" + std::to_string(st);
            pacer_.blocked(host, pace, why, st);
            run.put(host, "blocked", why);
            run.refuse(report_url, "blocked", why + " (HTTP " + std::to_string(st) + "); recorded, not bypassed");
            if (!original) return false;
        }
        if (st >= 500 && attempt < pace.max_retries) {
            pacer_.failed(host, pace, attempt);
            continue;
        }
        if (st == 304) run.add(host, "not_modified");
        for (const auto& credential : req.credentials)
            if (std::any_of(credential.path_prefixes.begin(), credential.path_prefixes.end(),
                            [&, path = url_split(response.final_url).path](const auto& prefix) { return under_path(path, prefix); }))
                response.session.push_back(credential.name);
        out = std::move(response);
        return true;
    }
    return false;
}

// Who the site answered: another account, route or name may be shown another page.
static std::string asked_as(const Site& site, const std::string& host) {
    std::string who = site.user_agent.empty() && !site.via_tor ? "" : "ua " + site.user_agent + (site.via_tor ? "\ntor" : "");
    for (const auto& header : site.session_headers)
        if (std::find(header.hosts.begin(), header.hosts.end(), host) != header.hosts.end())
            who += "\n" + header.name + " " + sha256_hex(read_api_secret(header.env).value_or(""));
    return who.empty() ? who : sha256_hex(who);
}

// A response that says no-store, or that varies on everything, is never the ground for a conditional request.
static bool conditional_reuse_allowed(const Response& response) {
    const auto names = [&](const char* header, const char* word) {
        for (const auto& part : split(ascii_lower(response.header(header)), ','))
            if (py_strip(split(part, '=')[0]) == word) return true;
        return false;
    };
    return !names("cache-control", "no-store") && !names("vary", "*");
}

bool Runner::validators_hold(const Run& run, const Site& site, const std::string& url, const Headers& headers) {
    const auto held = state_.control_get("validators:" + run.spec.watch_id, sha256_hex(site.site_id + "\n" + url));
    const auto who = asked_as(site, url_host(url));
    if (!held) return who.empty() && !site.validator_max_age;
    const auto note = json::parse(*held);
    const auto* at = note.find("at");
    for (const auto& [name, value] : headers)  // they must be the ones that answer came with
        if ((name == "If-None-Match" && value != note.str("etag")) || (name == "If-Modified-Since" && value != note.str("modified"))) return false;
    return !note.has("refused") && note.str("as") == who &&
           (!site.validator_max_age || (at && pacer_.now() - at->as_number() <= site.validator_max_age));
}

// Only what is out of the ordinary is written down, so an ordinary page costs no row.
void Runner::note_validators(const Run& run, const Site& site, const std::string& url, const Response& response) {
    const auto scope = "validators:" + run.spec.watch_id;
    const auto key = sha256_hex(site.site_id + "\n" + url);
    if (response.header("etag").empty() && response.header("last-modified").empty()) return;
    const auto who = asked_as(site, url_host(url));
    auto note = json::Value::object();
    if (!conditional_reuse_allowed(response)) note.set("refused", true);
    if (!who.empty()) note.set("as", who);
    if (site.validator_max_age) note.set("at", pacer_.now());
    if (note.size()) {
        note.set("etag", response.header("etag"));
        note.set("modified", response.header("last-modified"));
        state_.control_set(scope, key, json::dump(note));
    } else if (state_.control_get(scope, key)) state_.control_erase(scope, key);
}

Runner::Got Runner::get(Run& run, const Site& site, const std::string& url, const Headers& asked, bool cited,
                        std::FILE* output, long long media_cap, ResponseBodySink* body_sink,
                        const std::function<bool(const std::string&)>& redirect_scope, bool index_archive, bool item) {
    const bool versions = options_.versions && !output && !body_sink && !site.attended_browser && options_.versions->wants(url);
    const auto* route = site.via_tor ? "tor" : "http";
    const auto who = versions ? run.spec.impersonation_profile + "\n" + asked_as(site, url_host(url)) : "";
    auto headers = asked;
    if (versions) try {  // the first version must come whole
        if (!options_.versions->holds(url, route, who))
            std::erase_if(headers, [](const auto& header) { return header.first == "If-None-Match" || header.first == "If-Modified-Since"; });
    } catch (const std::exception& e) {
        run.refuse(url, "original_not_kept", e.what());
        return {};
    }
    // A page in a person's own browser is that person's, and a streamed or stored file has its own place.
    const bool kept = run.log && !output && !body_sink && !site.attended_browser && run.log->begin_page(site.site_id, url, site.content_types, item);
    auto got = get_through(run, site, url, headers, cited, output, media_cap, body_sink, redirect_scope, index_archive, item);
    if (kept && got.ok) run.log->keep_page(url, got.response);
    else if (kept) run.log->end_page(url);
    if (got.ok && versions) {
        try {
            options_.versions->keep(url, route, who, got.response);
        } catch (const std::exception& e) {
            run.refuse(url, "original_not_kept", e.what());
            return {};
        }
    }
    return got;
}

Runner::Got Runner::get_through(Run& run, const Site& site, const std::string& url, const Headers& asked, bool cited,
                                std::FILE* output, long long media_cap, ResponseBodySink* body_sink,
                                const std::function<bool(const std::string&)>& redirect_scope, bool index_archive, bool item) {
    const auto validator = [](const auto& header) { return header.first == "If-None-Match" || header.first == "If-Modified-Since"; };
    auto headers = asked;
    if (std::any_of(headers.begin(), headers.end(), validator) && !validators_hold(run, site, url, headers)) std::erase_if(headers, validator);
    Got got = get_origin(run, site, url, headers, cited, output, media_cap, body_sink, {}, item);
    if (got.ok && got.response.status == 304 && headers.size() != asked.size()) {
        run.refuse(url, "item_unavailable", "HTTP 304 to a request that asked for the whole page");
        return {};
    }
    const bool legacy_redirects = run.spec.record_source != "discord" && run.spec.record_source != "web_ranking" &&
        !options_.watch_request_max_items &&
        !output && !body_sink && !run.spec.publisher_articles && !site.naver && !site.first_alert && !site.render_html && !site.elsewhere;
    const bool plain = legacy_redirects && site.stop.empty();
    std::vector<std::string> hops;
    double elapsed = 0;
    while (got.ok && redirect_status(got.response.status)) {
        const auto location = got.response.header("location");
        if (location.empty()) break;
        const auto previous = got.response.final_url;
        const auto target = url_defrag(url_join(previous, location));
        hops.insert(hops.end(), got.response.hops.begin(), got.response.hops.end());
        if (site.elsewhere && !site.allows(url_host(target))) {
            move_elsewhere(run, site, url, target);
            return {};
        }
        if (plain && url_host(target) != url_host(url) && !site.allows(url_host(target))) {
            run.refuse(url, "out_of_scope", "redirected to " + target);
            return {};
        }
        const bool legacy_mission_host_changed = legacy_redirects && !options_.page_namespace.empty() &&
            url_host(target) != url_host(url);
        if (!network_change_allowed(site, previous, target)) {
            run.refuse(url, "redirect_out_of_scope", "moves between an onion site and the open web, to " + target);
            return {};
        }
        if (hops.size() >= static_cast<size_t>(run.spec.max_redirects) || (redirect_scope && !redirect_scope(target)) ||
            (!plain && url_split(previous).scheme == "https" && url_split(target).scheme != "https") || legacy_mission_host_changed) {
            run.refuse(url, "redirect_out_of_scope", "redirect limit, scheme, or host scope");
            return {};
        }
        if (run.spec.record_source != "discord" && !site.stop.empty()) {
            const auto destination = run.spec.publisher_articles ? publisher_url(target) : target;
            const auto archive_upgrade = [&] {
                if (!index_archive) return false;
                const auto from = url_split(previous);
                const auto to = url_split(target);
                const auto host = public_http_host(previous);
                return from.scheme == "http" && to.scheme == "https" && !host.empty() &&
                    public_http_host(target) == host && from.path == to.path &&
                    from.has_query == to.has_query && from.query == to.query;
            };
            if (!archive_upgrade() && std::any_of(site.stop.begin(), site.stop.end(), [&](const auto& pattern) {
                    return Regex(pattern).search(destination).has_value();
                })) {
                run.refuse(url, "redirect_out_of_scope", "redirect matches a site stop rule");
                return {};
            }
        }
        hops.push_back(previous);
        elapsed += got.response.elapsed;
        // The destination enters through its own terms, robots, pacing and deadline checks.
        got = get_origin(run, site, target, {}, false, output, media_cap, body_sink);
    }
    if (got.ok) {
        got.response.url = url;
        got.response.hops.insert(got.response.hops.begin(), hops.begin(), hops.end());
        got.response.elapsed += elapsed;
        if (got.response.status == 200 && !output && !body_sink) note_validators(run, site, url, got.response);
    }
    return got;
}

Runner::Got Runner::get_origin(Run& run, const Site& site, const std::string& url, const Headers& headers, bool cited,
                               std::FILE* output, long long media_cap, ResponseBodySink* body_sink,
                               const std::function<double()>& resource_time, bool item) {
    Got got;
    const bool watch_request = options_.watch_request_max_items > 0;
    const bool discord = run.spec.record_source == "discord";
    if (discord) {
        const auto access = site.discord_page_access(url);
        if (access != DiscordPageAccess::allowed ||
            (!discord_server_pages_host(url_host(url)) && !dynamic_cast<ReplayTransport*>(&transport_))) {
            run.refuse(url, "discord_public_page_out_of_scope",
                       access == DiscordPageAccess::excluded ? "excluded by site stop rules" : "");
            return got;
        }
    }
    const bool ranked = run.spec.record_source == "web_ranking";
    if (ranked && std::any_of(site.stop.begin(), site.stop.end(), [&](const auto& pattern) {
            return Regex(pattern).search(url).has_value();
        })) {
        run.refuse(url, "out_of_scope", "chart URL matches a site stop rule");
        return got;
    }
    const bool public_scope = discord || ranked || cited || watch_request || output || body_sink || run.spec.publisher_articles || site.naver || site.elsewhere ||
                              site.first_alert || site.render_html || options_.response_only;
    const bool honor_robots = site.robots.mode == "honor" || options_.response_only;
    const auto host = public_scope ? public_http_host(url) : url_host(url);
    if (host.empty() || !is_http_url(url)) {
        run.refuse(url, "invalid_url", "URL does not meet the acquisition scope");
        return got;
    }
    if (!owns_host(site, host)) {
        run.refuse(url, "out_of_scope", "host is not one of the site's hosts");
        return got;
    }
    if (!port_allowed(site, url)) {
        run.refuse(url, "port_not_allowed", "the site's ports leave out the one in this address");
        return got;
    }
    if (const bool onion = ends_with(host, ".onion"); site.via_tor && (onion ? !site.tor.onion || !is_onion_v3(host) : !site.tor.open_web)) {
        run.refuse(url, "tor_out_of_scope", onion && site.tor.onion ? "not a valid onion address" : "the site's tor settings leave this kind of address out");
        return got;
    }
    // D4: no recorded decision, no fetch. Checked before any request to the host, robots.txt included.
    got.gate = decisions_.gate(run.spec.record_source, host, site.terms_decision);
    if (!got.gate.ok) {
        run.refuse(url, got.gate.code, got.gate.detail);
        return got;
    }
    if (discord || !options_.allow_robots_override || site.render_html || options_.response_only) got.gate.robots_override = false;
    if (discord || ranked || watch_request || output || site.render_html || options_.response_only) got.gate.api_terms = false;
    if (!got.gate.api_terms) {
        RobotsEntry rules = robots_for(run, site, url, got.gate, public_scope, resource_time);
        got.robots = std::make_shared<RobotsEntry>(rules);
        bool allowed = rules.rules.allowed(url);
        if (site.robots.crawl_delay) got.gate.crawl_delay = rules.rules.crawl_delay();
        if (honor_robots && !allowed) {
            if (!got.gate.robots_override) {
                run.refuse(url, rules.status == "wait" ? "robots_wait" : "robots_disallowed",
                           rules.note.empty() ? "robots " + rules.status : rules.note);
                return got;
            }
            got.overridden = true;
            std::lock_guard<std::mutex> g(run.mu);
            run.overridden[host] += 1;
        }
    }
    const auto* redirect_rules = got.robots && honor_robots && !got.gate.robots_override
                                     ? &got.robots->rules : nullptr;
    got.declared_ua = discord || wikimedia_watch(site) || (site.first_alert && site.first_alert->movement);
    if (auto held = item && run.log ? run.log->saved(url) : std::nullopt) {
        got.response = std::move(*held);
        for (const auto& header : site.session_headers)
            if (std::find(header.hosts.begin(), header.hosts.end(), host) != header.hosts.end() &&
                std::any_of(header.path_prefixes.begin(), header.path_prefixes.end(),
                            [path = url_split(got.response.final_url).path](const auto& prefix) { return under_path(path, prefix); }))
                got.response.session.push_back(header.name);
        got.ok = true;
        return got;
    }
    got.ok = paced(run, site, url, headers, got.response, false, got.gate, public_scope, redirect_rules, output, media_cap,
                   nullptr, body_sink, resource_time);
    if (discord && got.ok && got.response.status == 200 &&
        got.response.content_type() != "text/html" && got.response.content_type() != "application/xhtml+xml") {
        run.refuse(url, "discord_public_html_required");
        got.ok = false;
    }
    return got;
}

namespace {

constexpr long long kBrowserBytes = 8 * 1024 * 1024;
constexpr long long kBrowserTotalBytes = 16 * 1024 * 1024;
constexpr long long kBrowserResources = 128;

json::Value browser_input(const Response& response) {
    auto page = json::Value::object();
    page.set("url", response.url);
    page.set("final_url", response.final_url);
    page.set("status", response.status);
    const auto type = response.content_type();
    page.set("content_type", type.empty() ? "application/octet-stream" : type);
    auto headers = json::Value::array();
    auto add_header = [&](const auto& header) {
        if (header.first == "set-cookie" || header.first == "set-cookie2") return;
        auto pair = json::Value::array();
        pair.push(header.first);
        pair.push(utf8_sanitize(header.second));
        headers.push(std::move(pair));
    };
    if (response.header_list.empty()) {
        for (const auto& header : response.headers) add_header(header);
    } else {
        for (const auto& header : response.header_list) add_header(header);
    }
    page.set("headers", std::move(headers));
    page.set("body_b64", base64_encode(response.body));
    return page;
}

}  // namespace

Runner::RenderedPage Runner::render_page(Run& run, const Site& site, const Response& response) {
    if (!options_.browser && (!options_.worker || !options_.worker->supports("render")))
        throw std::runtime_error("browser renderer unavailable");
    if (response.truncated || response.body.empty() || response.body.size() > kBrowserBytes)
        throw std::runtime_error("browser source exceeds the HTML input bounds");
    const auto scheme = url_split(response.final_url).scheme;
    using Clock = std::chrono::steady_clock;
    const auto seconds = std::min(run.spec.timeout_seconds, 120.0);
    const auto deadline = Clock::now() + std::chrono::duration<double>(seconds);
    const std::function<double()> time_left = [&] { return std::chrono::duration<double>(deadline - Clock::now()).count(); };
    long long requests = 0;
    auto bytes_left = kBrowserTotalBytes - static_cast<long long>(response.body.size());
    const auto in_scope = [&](const std::string& url) {
        if (!public_http_host(url).empty() && site.allows(url_host(url)) && (scheme != "https" || url_split(url).scheme == "https")) return true;
        run.refuse(url, "browser_resource_out_of_scope");
        return false;
    };
    const auto resource = [&](const std::string& url, long long maximum) -> std::optional<Response> {
        if (++requests > kBrowserResources) throw std::runtime_error("browser resource limit reached");
        if (bytes_left <= 0 || time_left() <= 0 || (options_.cancelled && options_.cancelled())) return std::nullopt;
        if (!options_.browser && !in_scope(url)) return std::nullopt;
        auto got = get_origin(run, site, url, {}, false, nullptr, std::min(bytes_left, maximum), nullptr, time_left);
        bytes_left -= static_cast<long long>(got.response.body.size());
        if (!got.ok || got.response.truncated || got.response.final_url != url ||
            got.response.status < 200 || got.response.status >= 400) return std::nullopt;
        return std::move(got.response);
    };
    json::Value result;
    if (options_.browser) {
        try {
            const auto made = options_.browser->render(response, in_scope, resource, run.spec.max_redirects, seconds, options_.cancelled);
            const auto& files = made.find("resources")->as_array();
            result = made;
            result.set("html", record::unpack(made.str("html")));
            result.set("resources", files.size());
            result.set("resources_refused", std::count_if(files.begin(), files.end(), [](const auto& file) { return record::given(file, "refusal"); }));
            if (run.browser_log) run.browser_log->rendered(response.final_url, made, seconds - time_left());
        } catch (const GhimeraRefused& e) {
            if (run.browser_log) run.browser_log->render_refused(response.final_url, e.code(), e.detail(), seconds - time_left());
            throw;
        }
    } else {
        auto request = browser_input(response);
        auto hosts = json::Value::array();
        for (const auto& host : site.hosts) hosts.push(host);
        request.set("hosts", std::move(hosts));
        request.set("timeout_seconds", seconds);
        result = run.call_worker(*options_.worker, "render", std::move(request), seconds, options_.cancelled, {},
                                 [&](const std::string& url, long long maximum) {
                                     const auto got = resource(url, maximum);
                                     auto reply = got ? browser_input(*got) : json::Value::object();
                                     reply.set("ok", got.has_value());
                                     return reply;
                                 });
    }
    auto html = result.str("html");
    if (html.empty() || html.size() > kBrowserBytes || result.str("source_sha256") != sha256_hex(response.body) ||
        result.str("html_sha256") != sha256_hex(html)) throw std::runtime_error("browser source or DOM verification failed");
    const auto resources = result.integer("resources", -1);
    const auto refused = result.integer("resources_refused", -1);
    static const Regex digest_pattern("^[0-9a-f]{64}$");
    if (resources < requests || resources > kBrowserResources || refused < 0 || refused > resources ||
        !digest_pattern.search(result.str("config_digest")) || !digest_pattern.search(result.str("browser_sha256")) ||
        result.str("driver_revision").empty()) throw std::runtime_error("browser evidence is incomplete");

    auto evidence = json::Value::object();
    evidence.set("source_sha256", result.str("source_sha256"));
    evidence.set("html_sha256", result.str("html_sha256"));
    evidence.set("config_digest", result.str("config_digest"));
    evidence.set("browser_sha256", result.str("browser_sha256"));
    evidence.set("driver_revision", result.str("driver_revision"));
    evidence.set("resources", resources);
    evidence.set("resources_refused", refused);
    run.count(site, "browser_rendered");
    if (const auto barrier = pages_->barrier("text/html", html); !barrier.empty()) {
        const auto host = url_host(response.final_url);
        pacer_.blocked(host, site.pace.value_or(run.spec.pace), barrier, response.status);
        run.put(host, "blocked", barrier);
        run.refuse(response.final_url, "blocked", barrier + " (seen once the page's scripts had run); recorded, not bypassed");
        throw BlockedPage(barrier);
    }
    return {std::move(html), std::move(evidence)};
}

json::Value Runner::capture_refs(Run& run, const Site& site, const std::string& item, const std::string& digest,
                                 const std::string& published_at, const std::vector<MediaPosition>& positions,
                                 const std::string& language, json::Value* readings) {
    auto refs = json::Value::array();
    if (positions.empty()) return refs;
    const auto decision = options_.media_admissions ?
        options_.media_admissions->find(run.spec.record_source, item, digest) : std::nullopt;
    if (!decision || !options_.media_store) {
        auto event = json::Value::object();
        event.set("source", run.spec.record_source);
        event.set("item_id", item);
        event.set("content_sha256", digest);
        event.set("filed_month", utc_day(parse_instant(published_at).value_or(pacer_.now())).substr(0, 7) + "-01");
        {
            std::lock_guard<std::mutex> lock(run.mu);
            run.media_pending.push_back(std::move(event));
        }
        run.count(site, "media_admission_pending", static_cast<int>(positions.size()));
        return refs;
    }
    Site attachment;
    attachment.via_tor = site.via_tor;
    attachment.tor = site.tor;
    attachment.user_agent = site.user_agent;
    attachment.ports = site.ports;
    attachment.robots = site.robots;
    attachment.robots.mode = "honor";
    attachment.hosts = site.hosts;
    attachment.session_headers = site.session_headers;
    for (const auto& seed : site.seeds) attachment.hosts.push_back(url_host(seed.url));
    attachment.hosts.insert(attachment.hosts.end(), site.media.hosts.begin(), site.media.hosts.end());
    auto& store = *options_.media_store;
    const auto catalog = "watch_media:" + store.identity();
    const bool held = *decision != MediaDecision::allow;
    for (const auto& position : positions) {
        if (options_.cancelled && options_.cancelled()) break;
        if (!options_.media_admissions->find(run.spec.record_source, item, digest)) break;
        const auto host = public_http_host(position.url);
        if (!held && (!attachment.allows(host) || !decisions_.gate(run.spec.record_source, host).ok)) {
            auto ref = json::Value::object();
            ref.set("ordinal", position.ordinal);
            ref.set("kind_index", position.kind_index);
            ref.set("kind", position.kind);
            ref.set("url", position.url);
            ref.set("outcome", "url_refused");
            refs.push(std::move(ref));
            run.count(site, "media_url_refused");
            continue;
        }
        const auto cache_key = sha256_hex(run.spec.record_source + "\n" + item + "\n" + digest + "\n" +
                                         run.spec.digest + "\n" + std::to_string(position.ordinal));
        if (!held) {
            if (auto known = state_.control_get(catalog, cache_key)) {
                refs.push(json::parse(*known));
                if (readings)
                    if (auto read = state_.control_get("picture_words:" + store.identity(), cache_key)) readings->push(json::parse(*read));
                continue;
            }
        }
        auto reader = [&](std::FILE* output, long long cap) {
            auto got = get(run, attachment, position.url, {}, false, output, cap);
            return got.ok ? std::move(got.response) : Response{};
        };
        const auto& reading = site.media.pictures ? site.media.pictures->reading : std::nullopt;
        const auto inspect = [&](const std::string& body, const std::string& sha256) -> std::string {
            json::Value found;
            const auto outcome = read_picture(run, site, position.url, body, language, found);
            if (outcome.empty() && readings) {
                found.set("ordinal", position.ordinal);
                state_.control_set("picture_words:" + store.identity(), cache_key, json::dump(found));
                readings->push(std::move(found));
            }
            return outcome;
        };
        auto ref = capture_media(position, *decision, reader, options_.media_spool_directory, store, state_, reading ? InspectPicture(inspect) : InspectPicture());
        const auto outcome = ref.str("outcome");
        if (outcome == "stored" || outcome == "stored_dedup")
            state_.control_set(catalog, cache_key, json::dump(ref));
        refs.push(std::move(ref));
        run.count(site, "media_" + outcome);
    }
    return refs;
}

std::string Runner::read_picture(Run& run, const Site& site, const std::string& url, const std::string& body, const std::string& language, json::Value& found) {
    const auto& wanted = *site.media.pictures->reading;
    auto* documents = options_.documents;
    docs::WordRules rules;
    rules.segmentation = wanted.page_segmentation;
    rules.min_confidence = wanted.min_word_confidence;
    rules.max_words = wanted.max_words;
    rules.max_chars = wanted.max_chars;
    rules.limits = ai::fields({{"max_pixels", wanted.max_pixels}, {"min_width", 1}, {"min_height", 1}, {"image_types", json::Array{"image/png", "image/jpeg", "image/webp"}}});
    try {
        if (!documents || !documents->reads_pictures()) throw std::runtime_error("the collector has no --documents file with a tesseract_library");
        rules.limits.set("max_image_bytes", documents->settings().max_input_bytes);
        if (wanted.words) rules.languages = docs::ocr_languages(wanted.language_routes, wanted.fallback_languages, language, true);
        for (const auto& one : rules.languages) documents->language_digest(one);
    } catch (const std::exception& e) {
        run.refuse(url, "picture_not_checked", e.what());
        return "store_failed";  // one of record_media's own words, which has it tried again
    }
    try {
        long long omitted = 0;
        auto ocr = docs::read_words(*documents, body, rules, options_.cancelled, &omitted);
        found = ai::fields({{"ocr", std::move(ocr)}, {"omitted_words", omitted}});
        return "";
    } catch (const docs::DocumentError& e) {
        run.refuse(url, "unsafe_picture", e.what());
        return "not_media";
    }
}

#include "runner_search.inc"

// ── one site ──

// A selector that used to match and has stopped is how a redesigned site shows itself.
void Runner::note_selectors(Run& run, const Site& site, const std::string& url, const Extracted& read) {
    constexpr int alarm = 10;
    const auto scope = "selector_misses:" + run.spec.watch_id;
    const auto note = [&](const char* field, const std::vector<std::string>& configured) {
        if (configured.empty()) return;
        const auto key = site.site_id + ":" + field;
        const auto before = state_.control_get(scope, key);
        if (std::find(read.missed.begin(), read.missed.end(), field) == read.missed.end()) {
            if (before) state_.control_erase(scope, key);
            return;
        }
        const int misses = (before ? std::stoi(*before) : 0) + 1;
        state_.control_set(scope, key, std::to_string(misses));
        run.count(site, (std::string("selector_missed_") + field).c_str());
        if (misses % alarm == 0)
            run.refuse(url, "selector_stopped_matching", std::string("extraction.") + field + " found nothing on the last " +
                       std::to_string(misses) + " pages; the site may have changed");
    };
    note("title", site.extraction.title);
    note("published", site.extraction.published);
    note("body", site.extraction.body);
    const auto& x = site.extraction;
    if (!x.selector_miss_limit || (x.title.empty() && x.published.empty() && x.body.empty() && x.author.empty())) return;
    auto health = selector_health(state_, run.spec.watch_id, site);
    ++health.pages;
    health.misses = read.missed.empty() ? 0 : health.misses + 1;
    health.fields = read.missed;
    health.last_url = url;
    if (health.misses >= x.selector_miss_limit) {
        health.set_aside = true;
        run.refuse(url, "selectors_set_aside", "extraction." + join(read.missed, " and extraction.") + " found nothing on " +
                   std::to_string(health.misses) + " pages in a row, so " + site.site_id +
                   " is read by the general reader until its selectors change or are reset");
    }
    save_selector_health(state_, run.spec.watch_id, site, health);
}

std::vector<std::tuple<std::string, std::string, std::string>> Runner::candidates(
    Run& run, const Site& site, std::vector<std::function<void()>>& checkpoints, bool& complete, int page_limit,
    bool durable_discovery, std::optional<bool> index_first, const ForumAdapter* forum) {
    const Spec& spec = run.spec;
    const bool bind_discovery_validators = spec.publisher_articles || spec.record_source == "discord";
    std::vector<std::tuple<std::string, std::string, std::string>> found;
    std::map<std::string, size_t> found_urls;
    struct Q {
        const Seed* seed;
        std::string url;
        bool backfill;
        std::string next_seed = {};
        int depth = 0;  // 1 and up: a section page found through `explore`
    };
    std::vector<Q> queue;
    for (const auto& seed : site.seeds)
        if (seed.kind != "records" && seed.kind != "api" && seed.kind != "youtube_atom" &&
            seed.kind != "jetstream" && seed.kind != "telegram" && seed.kind != "sitemap" && seed.kind != "search" &&
            !(spec.publisher_articles && spec.publisher_limits && seed.kind == "item"))
            queue.push_back({&seed, spec.publisher_articles ? publisher_url(seed.url) : seed.url, false});
    if (index_first)
        std::stable_partition(queue.begin(), queue.end(),
                              [index_first](const Q& q) { return (q.seed->kind == "index") == *index_first; });
    const auto seed_count = queue.size();
    const bool query_pagination = !site.paginate_query_parameter.empty();
    int pages = 0;
    std::set<std::string> visited;
    int backfill_left = site.backfill_pages_per_run;
    std::optional<std::string> cursor;
    if (backfill_left) cursor = state_.cursor(spec.watch_id, site.site_id);
    if (cursor && !cursor->empty()) {
        for (const auto& seed : site.seeds)
            if (seed.kind == "list" || seed.kind == "json") { queue.push_back({&seed, *cursor, true}); break; }
    }
    const auto seed_scope = "publisher_seed_next:" + spec.watch_id;
    if (spec.publisher_articles && spec.publisher_limits) {
        // A query-paginated archive shares the publisher budget with its listing heads.
        const auto count = query_pagination ? queue.size() : seed_count;
        const auto end = queue.begin() + count;
        for (size_t i = 0; i < count; ++i) queue[i].next_seed = queue[(i + 1) % count].url;
        if (auto next = state_.control_get(seed_scope, site.site_id)) {
            auto first = std::find_if(queue.begin(), end, [&](const Q& q) { return q.url == *next; });
            std::rotate(queue.begin(), first, end);
        }
    }
    for (const auto& seed : site.seeds) {
        if (seed.kind != "search") continue;
        for (auto& [url, title, date] : search_leads(run, site, seed)) {
            if (!found_urls.emplace(url, found.size()).second) continue;
            found.emplace_back(std::move(url), std::move(title), std::move(date));
            if (durable_discovery) state_.queue_watch_leads(spec.watch_id, site.site_id, {&found.back(), 1}, pacer_.now());
        }
    }
    const auto section_scope = "explore_read:" + spec.watch_id;
    std::vector<std::string> waiting;  // seeds this run had no room for
    std::set<std::string> paged;       // further pages of a list, which may wait
    while (!queue.empty() && !(options_.cancelled && options_.cancelled())) {
        Q q = queue.front();
        queue.erase(queue.begin());
        if (visited.count(q.url)) continue;
        const Seed& seed = *q.seed;
        if (durable_discovery && seed.kind != "index" && state_.watch_frontier_full(spec.watch_id, site.site_id)) {
            run.count(site, "watch_frontier_full");
            continue;
        }
        if (q.backfill) {
            if (backfill_left <= 0) continue;
            --backfill_left;
        } else {
            if (pages >= page_limit) {
                if (!q.depth && !paged.count(q.url)) waiting.push_back(q.url);
                continue;
            }
            ++pages;
        }
        visited.insert(q.url);
        if (seed.kind == "item") {
            auto url = spec.publisher_articles ? publisher_url(q.url) : q.url;
            if (!url.empty() && found_urls.emplace(url, found.size()).second) {
                found.emplace_back(std::move(url), "", "");
                if (durable_discovery) state_.queue_watch_leads(spec.watch_id, site.site_id, {&found.back(), 1}, pacer_.now());
            }
            continue;
        }
        if (seed.kind == "index") {
            discover_index(run, site, seed);
            continue;
        }
        if (!seed_kind_native(seed.kind)) {
            run.refuse(q.url, "seed_kind_not_native", seed.kind + " seeds run on the Python core until ported");
            continue;
        }
        std::string page_key = options_.page_namespace.empty() ? q.url : options_.page_namespace + " " + q.url;
        if (durable_discovery) {
            page_key = "watch discovery " + spec.watch_id + " " + site.site_id + " " + q.url;
        } else if (bind_discovery_validators || !site.document_config_sha256.empty()) {
            const auto prefix = spec.publisher_articles ? "publisher:" :
                spec.record_source == "discord" ? "discord:" : "document:";
            const auto kind = bind_discovery_validators ? " discovery " : " ";
            page_key = prefix + spec.watch_id + ":" + site.site_id + kind + q.url;
        }
        auto held = state_.page(page_key);
        Headers headers;
        const bool render_html = site.render_html && seed.kind == "list";
        // A page that leads to sections is always read in full: they may have changed though it has not.
        const bool leads_on = !site.explore.empty() && (seed.kind == "list" || seed.kind == "json") && q.depth < site.explore_depth;
        if (q.depth) state_.control_set(section_scope, sha256_hex(site.site_id + "\n" + q.url), std::to_string(pacer_.now()));
        if (held && !q.backfill && !render_html && !leads_on && (!bind_discovery_validators || held->response_url == q.url)) {
            if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
            if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
        }
        if (!reserve_publisher_request(run, site, true)) break;
        if (!q.next_seed.empty()) {
            if (query_pagination) {
                // Scheduling advances even after a refusal. The retained archive cursor advances only on success.
                state_.control_set(seed_scope, site.site_id, q.next_seed);
            } else {
                checkpoints.push_back([this, seed_scope, site_id = site.site_id, next = q.next_seed] {
                    state_.control_set(seed_scope, site_id, next);
                });
            }
        }
        Got got = get(run, site, q.url, headers);
        if (!got.ok) { if (q.backfill) complete = false; continue; }
        const Response& response = got.response;
        {
            std::lock_guard<std::mutex> g(run.mu);
            run.list_pages += 1;
        }
        run.count(site, "list_pages");
        if (response.status == 304) {
            if (bind_discovery_validators && (headers.empty() || !direct_response(response, q.url))) {
                if (q.backfill) complete = false;
                run.refuse(q.url, "list_unavailable", "HTTP 304 without a validator for the effective URL");
            } else run.count(site, "list_not_modified");
            continue;
        }
        if (response.status != 200 || ((bind_discovery_validators || durable_discovery) && response.truncated)) {
            if (q.backfill) complete = false;
            run.refuse(q.url, "list_unavailable", response.truncated ? "discovery document exceeded the response limit" :
                       "HTTP " + std::to_string(response.status));
            continue;
        }
        std::string body_sha;
        bool unchanged;
        std::vector<std::tuple<std::string, std::string, std::string>> links;
        std::optional<Listing> listing;
        try {
            auto rendered = render_html && renders(site, response)
                                ? render_page(run, site, response).html : std::string{};
            body_sha = sha256_hex(rendered.empty() ? response.body : rendered);
            unchanged = held && held->body_sha256 == body_sha && !q.backfill && !leads_on &&
                        (!bind_discovery_validators || held->response_url == response.final_url);
            if (!unchanged) {
                if (seed.lists_entries()) {
                    auto read = pages_->feed(spec, site, seed, response.body, response.final_url);
                    links = std::move(read.links);
                    listing = std::move(read.listing);
                } else if (rendered.empty()) {
                    links = pages_->list(spec, site, response.body, response.header("content-type"), response.final_url);
                } else {
                    links = pages_->list(spec, site, rendered, "text/html; charset=utf-8", response.final_url);
                }
                if (seed.attachments)
                    for (const auto& entry : listing->entries)
                        if (entry.attachment && !entry.url.empty()) links.emplace_back(entry.url, entry.title, "");
                if (seed.keep_document) emit_listing(run, site, seed, q.url, got, *listing);
            }
        } catch (const BlockedPage&) {
            if (q.backfill) complete = false;
            continue;
        } catch (const std::exception& e) {
            if (q.backfill) complete = false;
            run.refuse(q.url, "list_unreadable", e.what());
            continue;
        }
        const bool use_validators = !bind_discovery_validators || direct_response(response, q.url);
        checkpoints.push_back([this, url = page_key, etag = use_validators ? response.header("etag") : "",
                               modified = use_validators ? response.header("last-modified") : "", body_sha,
                               response_url = bind_discovery_validators ? response.final_url : ""] {
            state_.save_page(url, etag, modified, body_sha, pacer_.now(), response_url);
        });
        if (unchanged) {
            run.count(site, "list_unchanged");
            continue;
        }
        std::vector<std::string> page_next;
        if (listing && seed.kind == "json") note_api_relations(run, site, q.url, *listing);
        std::vector<std::pair<double, std::string>> sections;
        const auto page_start = found.size();
        for (const auto& [link, text, date_text] : links) {
            auto target = spec.publisher_articles ? publisher_url(url_join(response.final_url, link)) : link;
            if (target.empty()) continue;
            if (durable_discovery) {
                const auto address = url_split(target);
                if ((address.scheme != "http" && address.scheme != "https") ||
                    address.netloc.find('@') != std::string::npos) continue;
            }
            bool stopped = false;
            for (const auto& p : site.stop)
                if (Regex(p).search(target)) { stopped = true; break; }
            if (stopped) continue;
            std::string host = url_host(target);
            bool wanted = site.terms.empty();
            std::string hay = ascii_lower(text + " " + target);
            for (const auto& term : site.terms)
                if (hay.find(ascii_lower(term)) != std::string::npos) wanted = true;
            const bool section = !site.explore.empty() && std::any_of(site.explore.begin(), site.explore.end(),
                [&](const auto& p) { return Regex(p).search(target).has_value(); });
            // Without follow, an API's rows are pages, except those that lead to further answers of the API.
            bool follows = site.follow.empty() && (seed.kind == "json" ? !section : spec.publisher_articles && seed.kind == "feed");
            for (const auto& p : site.follow)
                if (Regex(p).search(target)) { follows = true; break; }
            bool paginates = false;
            for (const auto& p : site.paginate)
                if (Regex(p).search(target)) { paginates = true; break; }
            if (leads_on && section && site.allows(host) && !visited.count(target)) {
                const auto read = state_.control_get(section_scope, sha256_hex(site.site_id + "\n" + target));
                sections.emplace_back(read ? std::stod(*read) : 0.0, target);
            }
            if (follows && site.allows(host) && wanted) {
                auto [position, inserted] = found_urls.emplace(target, found.size());
                auto date = date_text;
                if (durable_discovery && !date.empty() && !parse_date(date, site.extraction.timezone)) date.clear();
                if (inserted) {
                    found.emplace_back(target, text, std::move(date));
                } else {
                    auto& lead = found[position->second];
                    auto& [prior_url, prior_title, prior_date] = lead;
                    if (spec.publisher_articles && prior_title.empty()) prior_title = text;
                    if (prior_date.empty() && !date.empty()) {
                        prior_date = std::move(date);
                        if (durable_discovery && position->second < page_start)
                            state_.queue_watch_leads(spec.watch_id, site.site_id, {&lead, 1}, pacer_.now());
                    }
                }
            } else if (paginates && site.allows(host)) {
                page_next.push_back(target);
            }
        }
        // Sections not read for longest go first, so a page limit still reaches all of them over time.
        std::stable_sort(sections.begin(), sections.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [_, target] : sections) queue.push_back({q.seed, target, false, {}, q.depth + 1});
        if (site.max_links_per_page && keep_first_new(run, site, found, found_urls, page_start, forum)) {
            // The rest are still on this page: forget that it was read, so the next run takes them.
            checkpoints.push_back([this, url = page_key] { state_.save_page(url, "", "", "", pacer_.now()); });
        }
        const auto new_leads = std::span(found).subspan(page_start);
        size_t unseen = new_leads.size();
        if (!new_leads.empty()) {
            std::vector<std::string> keys;
            keys.reserve(new_leads.size());
            for (const auto& [url, _, date] : new_leads)
                keys.push_back(page_item_key(spec, site, forum ? forum->thread_url(url) : url));
            const auto known = state_.known_keys(spec.watch_id, keys);
            unseen -= known.size();
            if (durable_discovery && forum) {
                // Retain the reviewed listing URL for rollback. Known threads already have a revisit checkpoint.
                std::vector<State::PublisherLead> pending;
                for (size_t i = 0; i < new_leads.size(); ++i)
                    if (!known.count(keys[i])) pending.push_back(new_leads[i]);
                state_.queue_watch_leads(spec.watch_id, site.site_id, pending, pacer_.now());
                if (site.conversation->follow_growth_seconds)
                    state_.transaction([&] {
                        for (size_t i = 0; i < new_leads.size(); ++i)
                            if (known.count(keys[i])) note_forum_growth(spec, *forum, keys[i], new_leads[i]);
                    });
            } else if (durable_discovery) {
                state_.queue_watch_leads(spec.watch_id, site.site_id, new_leads, pacer_.now());
            }
        }
        const auto& page_url = query_pagination ? response.final_url : q.url;
        std::string following = next_page(page_url, page_next, site.paginate_order, site.paginate_query_parameter);
        if (listing && seed.kind == "json")
            for (const auto& entry : listing->entries)
                if (entry.relation == "pagination" && following.empty() && link_admitted(site, entry.url)) following = entry.url;
        if (visited.count(following)) following.clear();
        if (q.backfill) {
            checkpoints.push_back([this, &spec, &site, following] { state_.set_cursor(spec.watch_id, site.site_id, following); });
            if (!following.empty()) queue.push_back({q.seed, following, true});
        } else if (!new_leads.empty() && unseen == new_leads.size() && !following.empty()) {
            queue.push_back({q.seed, following, false});  // every link here is new: catch up
            paged.insert(following);
            if (site.backfill_pages_per_run && !cursor) {
                checkpoints.push_back([this, &spec, &site, following] { state_.set_cursor(spec.watch_id, site.site_id, following); });
                cursor = following;
            }
        }
    }
    if (!waiting.empty() && !spec.publisher_limits)
        run.refuse(waiting.front(), "seeds_skipped", std::to_string(waiting.size()) + " of " + std::to_string(seed_count) +
                   " seeds were not read; raise max_pages_per_run");
    return found;
}

// Keeps the first max_links_per_page addresses of a page that are not known yet. True when some were left.
bool Runner::keep_first_new(Run& run, const Site& site, std::vector<State::PublisherLead>& found,
                            std::map<std::string, size_t>& places, size_t from, const ForumAdapter* forum) {
    std::vector<std::string> keys;
    for (size_t i = from; i < found.size(); ++i) {
        const auto& url = std::get<0>(found[i]);
        keys.push_back(page_item_key(run.spec, site, forum ? forum->thread_url(url) : url));
    }
    const auto known = state_.known_keys(run.spec.watch_id, keys);
    std::vector<State::PublisherLead> kept;
    int room = site.max_links_per_page, left = 0;
    for (size_t i = from; i < found.size(); ++i) {
        const auto& url = std::get<0>(found[i]);
        places.erase(url);
        if (!known.count(keys[i - from]) && room-- <= 0) { ++left; continue; }
        places.emplace(url, from + kept.size());
        kept.push_back(std::move(found[i]));
    }
    found.resize(from);
    found.insert(found.end(), std::make_move_iterator(kept.begin()), std::make_move_iterator(kept.end()));
    if (left) run.count(site, "links_left_for_later", left);
    return left > 0;
}

// Which page cites which, as the API says it: kept for the day the page itself is read.
void Runner::note_api_relations(Run& run, const Site& site, const std::string& page, const Listing& listing) {
    const auto scope = "api_relations:" + run.spec.watch_id;
    std::map<std::string, int> counted;
    state_.transaction([&] {
        for (const auto& entry : listing.entries) {
            if (entry.relation == "pagination" || entry.url.empty()) continue;
            ++counted[entry.relation];
            const auto key = page_item_key(run.spec, site, entry.url);
            auto held = json::parse(state_.control_get(scope, key).value_or("[]"));
            auto relation = json::Value::object();
            relation.set("relation", entry.relation);
            relation.set("page", page);
            relation.set("locator", entry.locator);
            const auto same = std::any_of(held.as_array().begin(), held.as_array().end(), [&](const auto& one) {
                return one.str("relation") == entry.relation && one.str("page") == page;
            });
            if (same || held.as_array().size() >= 50) continue;
            held.push(std::move(relation));
            state_.control_set(scope, key, json::dump(held));
        }
    });
    for (const auto& [relation, count] : counted) run.count(site, "api_" + relation, count);
}

// The list itself as an item: its summaries stay even when a page behind it can't be read.
void Runner::emit_listing(Run& run, const Site& site, const Seed& seed, const std::string& url, const Got& got, const Listing& listing) {
    const auto& response = got.response;
    if (response.truncated) throw std::runtime_error("the list exceeded the response limit");
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
    Extracted content;
    content.title = listing.title.empty() && !seed.title.empty() ? seed.title : listing.reading_title();
    content.body = listing.text();
    content.links = listing.links();
    if (content.links.size() > 1000) content.links.resize(1000);
    content.method = listing.format;
    content.language = !site.extraction.language.empty() ? site.extraction.language : listing.language;
    content.language_source = content.language.empty() ? "undetermined" : "declared";
    EventRecord event;
    event.item_kind = seed.kind == "json" ? "api_page" : "feed";
    event.provider = json::Value::object();
    event.provider.set("listing", listing.evidence());
    event.revision = sha256_hex(canonical_bytes(*event.provider.find("listing")));
    // Not the key a page has, so a revisit never reads the list as an article.
    const auto key = site.site_id + ":listing:" + url;
    if (emit_extracted(run, site, key, state_.item(run.spec.watch_id, key), false, url, "", got, std::move(content), raw, "",
                       &event) && !options_.stage_items) {
        std::lock_guard<std::mutex> lock(run.mu);
        run.raw.push_back(std::move(raw));
    }
}

// Threads outlive their scheduled revisits. The board list says how many posts each has, so a thread
// is queued only when it grew. The queue is durable: a list that stops changing keeps its pending reads.
void Runner::note_forum_growth(const Spec& spec, const ForumAdapter& forum, const std::string& key,
                               const State::PublisherLead& lead) {
    const auto& [url, text, _] = lead;
    const auto listed = forum.listed_posts(text);
    if (!listed) return;
    const auto conversation = state_.conversation(spec.watch_id, key);
    if (conversation && conversation->closed) return;
    const auto counted = state_.control_get("forum_listed:" + spec.watch_id, key);
    if (!conversation && !counted) {
        // Known before posts were kept: its growth starts here, and its older posts stay uncollected.
        state_.control_set("forum_listed:" + spec.watch_id, key, std::to_string(*listed));
        return;
    }
    // The count at the last growth read also bounds it, so a list that overstates a thread is read once.
    if (*listed <= std::max(conversation ? conversation->post_count : 0, counted ? std::stoi(*counted) : 0)) return;
    const auto scope = "forum_growth:" + spec.watch_id;
    auto pending = json::parse(state_.control_get(scope, key).value_or("{}"));
    if (pending.integer("listed") == *listed) return;
    pending.set("url", url);
    pending.set("listed", *listed);
    state_.control_set(scope, key, json::dump(pending));
}

std::vector<Runner::ForumGrowth> Runner::due_forum_growth(Run& run, const Site& site) {
    const Spec& spec = run.spec;
    const auto scope = "forum_growth:" + spec.watch_id;
    const auto prefix = site.site_id + ":";
    const double interval = site.conversation->follow_growth_seconds;
    const double now = pacer_.now();
    const double scheduled = site.revisit_after_seconds.empty() ? 0 : site.revisit_after_seconds.back();
    std::vector<ForumGrowth> due;
    int waiting = 0;
    for (std::string after = prefix;;) {
        const auto rows = state_.control_list(scope, after, 500);
        bool more = rows.size() == 500;
        for (const auto& [key, value] : rows) {
            if (!starts_with(key, prefix)) { more = false; break; }
            after = key;
            const auto known = state_.item(spec.watch_id, key);
            if (!known) { state_.control_erase(scope, key); continue; }
            // While revisits are still scheduled, they already cover the thread.
            if (known->revisits < static_cast<int>(site.revisit_after_seconds.size()) &&
                now - known->first_seen < scheduled + interval) continue;
            const auto pending = json::parse(value);
            if (const auto held = state_.conversation(spec.watch_id, key);
                held && (held->closed || held->post_count >= pending.integer("listed"))) {
                state_.control_erase(scope, key);  // a scheduled revisit read it first
                continue;
            }
            ++waiting;
            const auto* attempted = pending.find("attempted_at");
            const double last = std::max(known->last_seen, attempted ? attempted->as_number() : 0.0);
            if (now - last < interval) continue;
            due.push_back({key, pending.str("url"), static_cast<int>(pending.integer("listed")), last});
        }
        if (!more) break;
    }
    // The longest wait goes first, so a busy board cannot starve its quiet threads.
    std::stable_sort(due.begin(), due.end(), [](const auto& a, const auto& b) { return a.last_read < b.last_read; });
    if (due.size() > static_cast<size_t>(site.conversation->growth_reads_per_run))
        due.resize(static_cast<size_t>(site.conversation->growth_reads_per_run));
    if (waiting) run.count(site, "growth_waiting", waiting);
    return due;
}

void Runner::finish_forum_growth(const Spec& spec, const ForumGrowth& growth) {
    state_.transaction([&] {
        state_.control_set("forum_listed:" + spec.watch_id, growth.key, std::to_string(growth.listed));
        state_.control_erase("forum_growth:" + spec.watch_id, growth.key);
    });
}

int Runner::discover_publisher_sitemaps(Run& run, const Site& site, const std::vector<std::string>& roots, int page_limit) {
    if (roots.empty() || !page_limit) return 0;
    const auto& spec = run.spec;
    const auto pass = state_.begin_publisher_sitemaps(spec.watch_id, site.site_id, roots);
    std::vector<Regex> include, exclude;
    for (const auto& pattern : site.follow) include.emplace_back(pattern);
    for (const auto& pattern : site.stop) exclude.emplace_back(pattern);
    auto matches = [](const std::vector<Regex>& rules, const std::string& url) {
        return std::any_of(rules.begin(), rules.end(), [&](const Regex& rule) { return rule.search(url).has_value(); });
    };
    auto admitted = [&](const std::string& url) {
        return !url.empty() && site.allows(public_http_host(url)) && !matches(exclude, url);
    };
    std::vector<std::string> terms;
    for (const auto& term : site.terms) terms.push_back(ascii_lower(term));
    auto wanted = [&](const std::string& url) {
        if (terms.empty()) return true;
        const auto haystack = ascii_lower(url);
        return std::any_of(terms.begin(), terms.end(), [&](const auto& term) { return haystack.find(term) != std::string::npos; });
    };
    int attempted = 0;
    while (attempted < page_limit && !(options_.cancelled && options_.cancelled())) {
        auto work = state_.next_publisher_sitemap(spec.watch_id, site.site_id, pass);
        if (!work) break;
        auto retry = [&] { state_.retry_publisher_sitemap(spec.watch_id, site.site_id, work->url); };
        if (!admitted(work->url)) {
            ++attempted;
            run.refuse(work->url, "sitemap_out_of_scope", "sitemap leaves the site's discovery scope");
            retry();
            continue;
        }
        Headers headers;
        if (work->validator_binding == http_validator_binding(work->url, work->etag, work->last_modified, work->children)) {
            if (!work->etag.empty()) headers.emplace_back("If-None-Match", work->etag);
            if (!work->last_modified.empty()) headers.emplace_back("If-Modified-Since", work->last_modified);
        }
        if (!reserve_publisher_request(run, site, true)) break;
        ++attempted;
        auto got = get(run, site, work->url, headers);
        if (!got.ok) {
            if (!(options_.cancelled && options_.cancelled())) retry();
            continue;
        }
        const auto& response = got.response;
        run.count(site, "sitemap_pages");
        if ((response.status != 200 && response.status != 304) || response.truncated) {
            run.refuse(work->url, "sitemap_unavailable", response.truncated ? "sitemap exceeded the response limit" :
                       "HTTP " + std::to_string(response.status));
            retry();
            continue;
        }
        try {
            Sitemap map;
            if (response.status == 304) {
                if (work->children.empty() || headers.empty() || !direct_response(response, work->url))
                    throw std::runtime_error("sitemap returned 304 without a validator for the effective URL");
                const auto cached = json::parse(work->children);
                for (const auto& child : cached.as_array()) map.children.push_back(child.as_string());
                run.count(site, "sitemap_not_modified");
            } else {
                constexpr long long max_xml = 8 * 1024 * 1024;
                map = pages_->sitemap(response.body, response.final_url, std::min(max_xml, spec.max_body_bytes),
                                   State::publisher_frontier_limit);
                const bool use_validators = direct_response(response, work->url);
                work->etag = use_validators ? response.header("etag") : "";
                work->last_modified = use_validators ? response.header("last-modified") : "";
            }
            json::Array cached;
            std::vector<std::string> children;
            std::set<std::string> seen;
            for (const auto& link : map.children) {
                auto url = publisher_url(link);
                if (admitted(url) && seen.insert(url).second) {
                    cached.emplace_back(url);
                    children.push_back(std::move(url));
                }
            }
            work->children = json::dump(cached);
            work->validator_binding = http_validator_binding(work->url, work->etag, work->last_modified, work->children);
            seen.clear();
            std::vector<State::PublisherLead> articles;
            for (const auto& [link, published] : map.articles) {
                auto url = spec.publisher_articles ? publisher_url(link) : url_defrag(link);
                if (!admitted(url) || py_len(url) > 1024 || !wanted(url) || (!include.empty() && !matches(include, url)) ||
                    !seen.insert(url).second) continue;
                articles.emplace_back(std::move(url), "", publisher_date(published) ? published : "");
            }
            if (!spec.publisher_articles) {
                // An ordinary watch keeps its leads in the queue its feeds and boards use.
                state_.queue_watch_leads(spec.watch_id, site.site_id, articles, pacer_.now());
                articles.clear();
            }
            state_.finish_publisher_sitemap(spec.watch_id, site.site_id, pass, *work, children, articles);
        } catch (const std::exception& error) {
            retry();
            run.refuse(work->url, "sitemap_unreadable", error.what());
        }
    }
    return attempted;
}

void Runner::discover_index(Run& run, const Site& site, const Seed& seed) {
    const auto& watch = run.spec.watch_id;
    const std::string page_key = "index pointer " + watch + " " + site.site_id + " " + seed.url;
    Headers headers;
    if (auto cached = state_.page(page_key)) {
        if (!cached->etag.empty()) headers.emplace_back("If-None-Match", cached->etag);
        if (!cached->last_modified.empty()) headers.emplace_back("If-Modified-Since", cached->last_modified);
    }
    const auto pointer = get(run, site, seed.url, headers);
    if (pointer.ok) {
        {
            std::lock_guard<std::mutex> g(run.mu);
            ++run.list_pages;
        }
        run.count(site, "list_pages");
        const auto& response = pointer.response;
        if (response.status == 200 && !response.truncated) {
            const auto body_sha = sha256_hex(response.body);
            const auto held = state_.page(page_key);
            if (!held || held->body_sha256 != body_sha) {
                std::vector<IndexWindow> files;
                try {
                    files = index_files(decode_body(response.body, response.header("content-type"), nullptr, site.extraction.default_encoding), seed);
                } catch (const std::exception& error) {
                    run.refuse(seed.url, "list_unreadable", error.what());
                    return;
                }
                std::erase_if(files, [&](const IndexWindow& file) {
                    const auto host = url_host(file.url);
                    return !site.allows(host) && host != url_host(seed.url);
                });
                state_.queue_index_files(watch, site.site_id, seed.url, files);
            } else {
                run.count(site, "list_unchanged");
            }
            state_.save_page(page_key, response.header("etag"), response.header("last-modified"), body_sha, pacer_.now());
        } else if (response.status == 304) {
            run.count(site, "list_not_modified");
        } else {
            run.refuse(seed.url, "list_unavailable", response.truncated ? "index pointer exceeded the byte limit" :
                       "HTTP " + std::to_string(response.status));
        }
    }
}

void Runner::read_indexes(Run& run, const Site& site, const ForumAdapter* forum) {
    const auto& watch = run.spec.watch_id;
    const auto stopped = [&] { return options_.cancelled && options_.cancelled(); };
    if (stopped()) return;
    std::vector<std::pair<IndexFile, const Seed*>> files;
    for (const auto& seed : site.seeds) {
        if (seed.kind != "index") continue;
        for (auto& file : state_.pending_index_files(watch, site.site_id, seed.url, seed.index_files_per_run))
            files.emplace_back(std::move(file), &seed);
    }
    if (files.empty()) return;
    // All pointer feeds have now been polled. Give newly named archives precedence over
    // backfill windows, with file registration order breaking ties across pointer feeds.
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        const auto& x = a.first;
        const auto& y = b.first;
        return std::tuple{x.attempted_at, !x.named, x.id} < std::tuple{y.attempted_at, !y.named, y.id};
    });
    const auto compile = [](const std::vector<std::string>& patterns) {
        std::vector<Regex> result;
        for (const auto& pattern : patterns) result.emplace_back(pattern);
        return result;
    };
    const auto follow = compile(site.follow), stop = compile(site.stop);
    const auto matches = [](const auto& patterns, const std::string& url) {
        return std::any_of(patterns.begin(), patterns.end(), [&](const auto& pattern) { return pattern.search(url).has_value(); });
    };
    std::vector<std::string> terms;
    terms.reserve(site.terms.size());
    for (const auto& term : site.terms) terms.push_back(ascii_lower(term));
    const auto admitted = [&](const std::string& url) {
        if (!site.allows(url_host(url)) || matches(stop, url) || !matches(follow, url)) return false;
        if (terms.empty()) return true;
        const auto lower = ascii_lower(url);
        return std::any_of(terms.begin(), terms.end(), [&](const auto& term) { return lower.find(term) != std::string::npos; });
    };
    for (const auto& [pending, source] : files) {
        const auto& file = pending.url;
        const auto& seed = *source;
        if (stopped()) break;
        if (state_.index_backlog_full(watch, site.site_id, site.max_items_per_run)) break;
        const double now = pacer_.now();
        state_.attempt_index_file(watch, site.site_id, file, now);
        // The index already named this archive. A same-resource HTTPS upgrade is
        // still that archive when the article exclusions would stop a ZIP link.
        auto got = get(run, site, file, {}, false, nullptr, 0, nullptr, {}, true);
        if (stopped()) break;
        if (!got.ok) continue;
        const auto& response = got.response;
        if (response.status == 404 || response.status == 410) {
            if (!state_.finish_index_file(watch, site.site_id, seed.url, file, "", {}, now, stopped)) break;
            run.count(site, "index_files_absent");
            continue;
        }
        if (response.status != 200 || response.truncated) {
            run.refuse(file, "index_unavailable", response.truncated ? "index file exceeded the byte limit" :
                       "HTTP " + std::to_string(response.status));
            continue;
        }
        std::optional<std::vector<std::string>> decoded;
        try {
            // ZIP expansion is bounded independently of the compressed response.
            const auto compressed_limit = static_cast<size_t>(std::min<long long>(run.spec.max_body_bytes, 64LL << 20));
            decoded = index_links(response.body, seed, compressed_limit * 8, admitted, stopped);
        } catch (const std::exception& error) {
            run.refuse(file, "index_unreadable", error.what());
            continue;
        }
        if (!decoded) break;
        auto& urls = *decoded;
        const auto source_key = [&](const std::string& url) {
            return item_key(site, forum ? forum->thread_url(url) : url);
        };
        // Release the state lock between lookups so the control socket can accept cancellation.
        constexpr size_t lookup_batch = 512;
        std::vector<std::string> keys;
        keys.reserve(lookup_batch);
        std::set<std::string> queued;
        auto selected = urls.begin();
        for (size_t offset = 0; offset < urls.size(); offset += lookup_batch) {
            if (stopped()) return;
            const auto count = std::min(lookup_batch, urls.size() - offset);
            keys.clear();
            for (size_t i = 0; i < count; ++i) keys.push_back(source_key(urls[offset + i]));
            const auto known = state_.known_keys(watch, keys);
            for (size_t i = 0; i < count; ++i) {
                if (known.count(keys[i]) || !queued.insert(std::move(keys[i])).second) continue;
                auto url = urls.begin() + offset + i;
                if (selected != url) *selected = std::move(*url);
                ++selected;
            }
        }
        urls.erase(selected, urls.end());
        if (stopped()) break;
        if (!state_.finish_index_file(watch, site.site_id, seed.url, file,
                                      sha256_hex(response.body), urls, now, stopped)) break;
        run.count(site, "index_files_read");
    }
}

bool Runner::reserve_request_item(const std::string& run_id, const std::string& key) {
    if (!options_.watch_request_max_items) return true;
    const auto reserved = "watch_request_items:" + run_id;
    const auto item = sha256_hex(key);
    bool admitted = false;
    state_.transaction([&] {
        if (state_.control_get(reserved, item)) {
            admitted = true;
            return;
        }
        auto count = state_.control_get("watch_request_item_count", run_id);
        const int used = count ? std::stoi(*count) : 0;
        if (used >= options_.watch_request_max_items) return;
        state_.control_set(reserved, item, "1");
        state_.control_set("watch_request_item_count", run_id, std::to_string(used + 1));
        admitted = true;
    });
    return admitted;
}

void Runner::discover_publisher_site(Run& run, const Site& site) {
    const Spec& spec = run.spec;
    std::vector<std::function<void()>> checkpoints;
    bool complete = true;
    int page_limit = site.max_pages_per_run;
    if (run.discovery.limit) {
        std::lock_guard<std::mutex> guard(run.discovery.mu);
        page_limit = std::min(page_limit, run.discovery.allowance.at(site.site_id));
    }
    std::vector<std::string> roots;
    for (const auto& seed : site.seeds)
        if (seed.kind == "sitemap") roots.push_back(publisher_url(seed.url));
    std::string next_turn;
    const auto turn_scope = "publisher_discovery_turn:" + spec.watch_id;
    if (!roots.empty()) {
        const bool mixed = std::any_of(site.seeds.begin(), site.seeds.end(), [&](const Seed& seed) {
            return seed.kind == "list" || seed.kind == "feed" || (seed.kind == "item" && !spec.publisher_limits);
        });
        int map_limit = mixed ? page_limit / 2 : page_limit;
        if (mixed && page_limit == 1) {
            map_limit = state_.control_get(turn_scope, site.site_id) == "list" ? 0 : 1;
            next_turn = map_limit ? "list" : "sitemap";
        }
        page_limit -= discover_publisher_sitemaps(run, site, roots, map_limit);
    }
    auto cands = candidates(run, site, checkpoints, complete, page_limit);
    const bool saved = state_.queue_publisher_leads(spec.watch_id, site.site_id, cands);
    if (!saved) run.refuse(site.seeds.front().url, "publisher_frontier_full", "draining the saved article frontier");
    else if (complete && !(options_.cancelled && options_.cancelled()))
        state_.transaction([&] { for (const auto& checkpoint : checkpoints) checkpoint(); });
    if (!next_turn.empty() && !(options_.cancelled && options_.cancelled()))
        state_.control_set(turn_scope, site.site_id, next_turn);
}

void Runner::site(Run& run, const Site& site) {
    if (const auto why = pages_->unsupported(site); !why.empty()) { run.refuse(site.seeds.front().url, "sealed_pages_unsupported", why); return; }
    if (!site.seeds.empty() && site.seeds.front().ranked_chart) {
        emit_ranked_chart(run, site, site.seeds.front());
        return;
    }
    if (site.first_alert) { emit_first_alert(run, site); return; }
    if (site.naver) { emit_naver(run, site); return; }
    if (site.discord_messages && !site.discord_messages->next.empty()) { read_discord_pages(run, site); return; }
    const auto described = pages_->sealed() && site.conversation ? pages_->forum(run.spec, site) : site.thread ? recipe_forum(site) : nullptr;
    const auto* forum = described ? described.get() :
        site.conversation ? &forum_adapter(site.conversation->dialect) : nullptr;
    const Spec& spec = run.spec;
    std::vector<std::function<void()>> checkpoints;
    bool complete = true;
    std::vector<State::PublisherLead> cands;
    const bool has_index = std::any_of(site.seeds.begin(), site.seeds.end(),
                                      [](const auto& seed) { return seed.kind == "index"; });
    const bool mixed_index = has_index && std::any_of(site.seeds.begin(), site.seeds.end(),
        [](const auto& seed) { return seed.kind == "item" || seed.kind == "list" || seed.lists_entries(); });
    const bool article_feeds = !forum && !site.discord_messages &&
        std::any_of(site.seeds.begin(), site.seeds.end(), [](const auto& seed) { return seed.lists_entries(); });
    const bool forum_board = forum &&
        std::any_of(site.seeds.begin(), site.seeds.end(), [](const auto& seed) { return seed.kind == "list"; });
    const auto seeded = [&](const char* kind) {
        return std::any_of(site.seeds.begin(), site.seeds.end(), [&](const auto& seed) { return seed.kind == kind; });
    };
    const bool sitemaps = !spec.publisher_articles && seeded("sitemap");
    const bool durable_discovery = !spec.publisher_articles &&
        (mixed_index || article_feeds || forum_board || sitemaps || seeded("search") || !site.read_linked.empty() || site.references);
    const std::optional<bool> index_first = mixed_index ?
        std::optional(state_.index_first(spec.watch_id, site.site_id)) : std::nullopt;
    if (spec.publisher_articles) {
        if (!spec.publisher_limits) discover_publisher_site(run, site);
        else {
            std::vector<State::PublisherLead> direct;
            for (const auto& seed : site.seeds)
                if (seed.kind == "item") {
                    auto url = publisher_url(seed.url);
                    if (!url.empty()) direct.emplace_back(std::move(url), "", "");
                }
            if (!state_.queue_publisher_leads(spec.watch_id, site.site_id, direct))
                run.refuse(site.seeds.front().url, "publisher_frontier_full", "draining the saved article frontier");
        }
        cands = state_.publisher_leads(spec.watch_id, site.site_id, site.max_items_per_run);
    } else {
        int page_limit = site.max_pages_per_run;
        if (sitemaps && !state_.watch_frontier_full(spec.watch_id, site.site_id)) {
            std::vector<std::string> roots;
            for (const auto& seed : site.seeds) if (seed.kind == "sitemap") roots.push_back(publisher_url(seed.url));
            const bool also_lists = seeded("list") || seeded("feed");
            page_limit -= discover_publisher_sitemaps(run, site, roots, also_lists ? std::max(1, page_limit / 2) : page_limit);
        }
        cands = candidates(run, site, checkpoints, complete, page_limit, durable_discovery, index_first, forum);
        if (durable_discovery) {
            // A rolling feed or board cannot remove leads after the discovery checkpoint advances.
            if (complete && !checkpoints.empty() && !(options_.cancelled && options_.cancelled()))
                state_.transaction([&] { for (const auto& checkpoint : checkpoints) checkpoint(); });
            checkpoints.clear();
            // Known discoveries may be acknowledged without spending an article request.
            const auto limit = mixed_index ? site.max_items_per_run : std::max(500, site.max_items_per_run);
            cands = state_.pending_watch_leads(spec.watch_id, site.site_id, limit);
        }
    }
    std::map<std::string, IndexLink> indexed;
    std::map<std::string, size_t> discovered;
    if (durable_discovery || has_index)
        for (size_t i = 0; i < cands.size(); ++i) discovered.emplace(std::get<0>(cands[i]), i);
    if (has_index) {
        read_indexes(run, site, forum);
        if (options_.cancelled && options_.cancelled()) {
            run.count(site, "index_links_pending", state_.pending_index_count(spec.watch_id, site.site_id, INT_MAX));
            return;
        }
        auto links = state_.pending_index_links(spec.watch_id, site.site_id, site.max_items_per_run);
        std::vector<std::tuple<std::string, std::string, std::string>> merged;
        merged.reserve(cands.size() + links.size());
        const bool prefer_index = index_first.value_or(false);
        const auto append_ordinary = [&](size_t i) {
            if (i < cands.size() && !indexed.count(std::get<0>(cands[i]))) merged.push_back(cands[i]);
        };
        for (size_t i = 0; i < std::max(cands.size(), links.size()); ++i) {
            if (!prefer_index) append_ordinary(i);
            if (i < links.size()) {
                std::string url = links[i].url;
                const auto ordinary = discovered.find(url);
                if (ordinary == discovered.end()) merged.emplace_back(url, "", "");
                else if (ordinary->second > i || (prefer_index && ordinary->second == i))
                    merged.push_back(cands[ordinary->second]);
                indexed.emplace(std::move(url), std::move(links[i]));
            }
            if (prefer_index) append_ordinary(i);
        }
        cands = std::move(merged);
    }
    std::set<std::string> listed;
    for (const auto& c : cands) listed.insert(std::get<0>(c));
    const auto ptt_retry_scope = "ptt_revisit_retry:" + spec.watch_id;
    const auto ptt_retry_seconds = forum && spec.record_source == "ptt" && !site.revisit_after_seconds.empty()
        ? site.revisit_after_seconds.front() : 0;
    const auto ptt_revisit_held = [&](const std::string& key) {
        if (ptt_retry_seconds <= 0) return false;
        const auto saved = state_.control_get(ptt_retry_scope, key);
        return saved && json::parse(*saved).as_number() > pacer_.now();
    };
    int held_revisits = 0;
    // Structured rows are revisited through their document. Only direct-fetch item keys
    // can enter the URL revisit queue, including records previously written by Python.
    std::optional<PublisherScope> publisher_scope;
    if (spec.publisher_articles && !site.revisit_after_seconds.empty()) publisher_scope.emplace(site);
    const auto from_url = [&](const std::string& held_key, const std::string& url) {
        if (held_key != page_item_key(spec, site, url) || (publisher_scope && !publisher_scope->article(url)))
            return false;
        if (!ptt_revisit_held(held_key)) return true;
        // A listed article is checked again below when reading the saved discoveries.
        if (!listed.count(url)) ++held_revisits;
        return false;
    };
    if (std::any_of(site.seeds.begin(), site.seeds.end(), [](const auto& seed) { return seed.kind != "records"; }))
        for (const auto& u : state_.due_revisits(spec.watch_id, site.site_id, site.revisit_after_seconds,
                                                 pacer_.now(), 500, from_url))
            if (!listed.count(u)) cands.emplace_back(u, "", "");
    if (held_revisits) run.count(site, "ptt_revisits_deferred", held_revisits);
    std::map<std::string, ForumGrowth> grown;
    std::set<std::string> unfinished;  // long threads whose later pages are still to read
    const auto listed_count = static_cast<std::ptrdiff_t>(cands.size());
    if (described) {
        const auto rows = state_.control_list("thread_more:" + spec.watch_id, site.site_id + ":", 500);
        for (const auto& [key, thread] : rows) {
            if (!starts_with(key, site.site_id + ":") ||
                unfinished.size() >= static_cast<size_t>(site.conversation->growth_reads_per_run)) break;
            unfinished.insert(key);
            cands.emplace_back(thread, "", "");
        }
        if (!unfinished.empty()) run.count(site, "threads_unfinished", static_cast<int>(rows.size()));
    }
    if (forum && site.conversation->follow_growth_seconds)
        for (auto& growth : due_forum_growth(run, site)) {
            cands.emplace_back(growth.url, "", "");
            grown.emplace(growth.key, std::move(growth));
        }
    if (described && static_cast<std::ptrdiff_t>(cands.size()) > listed_count) {
        // A busy board always lists more new threads than a run has room for, so known ones take every other turn.
        const std::vector due(std::make_move_iterator(cands.begin() + listed_count), std::make_move_iterator(cands.end()));
        cands.resize(static_cast<size_t>(listed_count));
        const auto fresh = std::exchange(cands, {});
        auto next = due.begin();
        for (const auto& lead : fresh) {
            const bool unread = !state_.item(spec.watch_id, page_item_key(spec, site, forum->thread_url(std::get<0>(lead))));
            cands.push_back(lead);
            if (unread && next != due.end()) cands.push_back(*next++);
        }
        cands.insert(cands.end(), next, due.end());
    }
    {
        std::lock_guard<std::mutex> g(run.mu);
        run.candidates += static_cast<int>(cands.size());
    }
    std::set<std::string> watched;
    for (const auto& s : site.seeds)
        if (s.kind == "item") watched.insert(spec.publisher_articles ? publisher_url(s.url) : s.url);
    const bool publisher_import = spec.publisher_articles && options_.page_namespace.empty() &&
        has_publisher_import(state_, spec.record_source);
    const auto links_checked = "publisher_links_checked:" + spec.watch_id;
    const auto publisher_delivery = spec.record_source + "_delivery:" + spec.watch_id;
    const bool plain_articles = plain_article_source(spec) && !forum && !site.discord_messages;
    const auto article_validators = "article_validators:" + spec.watch_id;
    const bool publication_hints = spec.publisher_articles || article_feeds;
    const auto date_scope = publication_discovery_scope(spec);
    const auto parse_hint = [&](const std::string& hint) {
        return spec.publisher_articles ? publisher_date(hint) : parse_date(hint, site.extraction.timezone);
    };
    int fetched = 0;
    int discord_messages_emitted = 0;
    const bool paginated_comments = site.publisher_comments && !site.publisher_comments->next.empty();
    const auto comment_room = [&](const char* kind, int limit) {
        if (limit == 0 || !options_.resumable_run) return limit;
        const auto stored = state_.control_get(kind + spec.watch_id, site.site_id);
        if (stored) {
            const auto budget = json::parse(*stored);
            if (budget.str("run_id") == run.run_id)
                return limit - static_cast<int>(std::clamp<int64_t>(budget.integer("used"), 0, limit));
        }
        return limit;
    };
    int publisher_comments_room = comment_room("publisher_comment_items:", site.publisher_comments ?
        site.publisher_comments->items_per_run : 0);
    int publisher_comment_pages_room = comment_room("publisher_comment_pages:", paginated_comments ?
        site.publisher_comments->pages_per_run : 0);
    const auto publisher_comment_turn = "publisher_comment_turn:" + spec.watch_id;
    if (paginated_comments && state_.control_get(publisher_comment_turn, site.site_id) == "comments")
        read_publisher_comment_pages(run, site, publisher_comments_room, publisher_comment_pages_room, fetched, 1);
    double now = pacer_.now();
    std::set<std::string> done_keys;
    for (const auto& [raw_url, link_text, date_text] : cands) {
        const auto origin = indexed.find(raw_url);
        const auto* index = origin == indexed.end() ? nullptr : &origin->second;
        const bool watch_lead = durable_discovery && discovered.count(raw_url);
        auto finish_lead = [&] {
            if (index) state_.finish_index_link(spec.watch_id, site.site_id, raw_url);
            if (watch_lead) state_.finish_watch_lead(spec.watch_id, site.site_id, raw_url);
            if (spec.publisher_articles) state_.finish_publisher_lead(spec.watch_id, site.site_id, raw_url);
        };
        std::string url = forum ? forum->thread_url(raw_url) : raw_url;
        std::string key = page_item_key(spec, site, url);
        if (!done_keys.insert(key).second) continue;  // the same thread listed twice (l50 and full URL)
        auto known = options_.afresh ? std::nullopt : state_.item(spec.watch_id, key);
        const bool document_refresh = known && !site.document_config_sha256.empty() &&
            state_.control_get("document_policy:" + spec.watch_id, key) != site.document_config_sha256;
        const bool discord_refresh = site.discord_messages && known &&
            !starts_with(known->content_sha256, discord_page_revision(spec));
        const auto publisher_discovery = spec.publisher_articles && known
            ? json::parse(state_.control_get(date_scope, key).value_or("{}"))
            : json::Value::object();
        // Article validators cover its bytes. Discovery can change the fallback headline or date independently.
        bool date_refresh = false;
        if (known && publication_hints && !date_text.empty()) {
            const auto prior = spec.publisher_articles ? publisher_discovery.str("published") :
                                                        state_.control_get(date_scope, key).value_or("");
            if (date_text != prior) {
                const auto incoming = parse_hint(date_text);
                const auto previous = parse_hint(prior);
                date_refresh = incoming && (!previous || incoming->iso != previous->iso ||
                                            incoming->precision != previous->precision);
            }
        }
        const bool headline_refresh = known && spec.publisher_articles && !link_text.empty() &&
            link_text != publisher_discovery.str("title");
        const bool discovery_refresh = date_refresh || headline_refresh;
        const auto growth = known ? grown.find(key) : grown.end();
        bool revisit = false;
        if (known && !document_refresh && !discord_refresh && !watched.count(raw_url) &&
            !(spec.publisher_articles && listed.count(raw_url))) {
            revisit = known->revisits < static_cast<int>(site.revisit_after_seconds.size()) &&
                      now - known->first_seen >= site.revisit_after_seconds[static_cast<size_t>(known->revisits)];
            if (revisit && ptt_revisit_held(key)) {
                finish_lead();  // The existing article checkpoint keeps the revisit pending.
                run.count(site, "ptt_revisits_deferred");
                continue;
            }
            if (!revisit && !discovery_refresh && growth == grown.end() && !unfinished.count(key)) {
                finish_lead();
                std::lock_guard<std::mutex> g(run.mu);
                run.skipped_known += 1;
                continue;
            }
        }
        if (options_.cancelled && options_.cancelled()) { complete = false; break; }
        if (site.elsewhere && watch_lead && fetched < site.max_items_per_run && !try_elsewhere(run, key)) {
            finish_lead();
            continue;
        }
        if (fetched >= site.max_items_per_run ||
            (site.discord_messages ? discord_messages_emitted >= site.max_items_per_run :
                                    !reserve_request_item(run.run_id, key))) {
            complete = false;
            run.count(site, "deferred");
            continue;
        }
        bool publisher_link_refresh = known && spec.publisher_articles && starts_with(known->content_sha256, "publisher:");
        // Earlier builds could replace the imported digest without staging an external item.
        if (known && publisher_import && !publisher_link_refresh && !state_.control_get(links_checked, key) &&
            !state_.control_get(publisher_delivery, key))
            publisher_link_refresh = !state_.has_pending_watch(spec.record_source, spec.watch_id, site.site_id, known->item_id);
        const auto binding = known && (plain_articles || spec.publisher_articles) ?
            article_validator_binding(url, *known) : "";
        const bool plain_link_refresh = plain_articles && !binding.empty() &&
            state_.control_get(article_validators, key) != binding;
        Headers headers;
        const std::string full_url = forum ? forum->read_url(url) : url;
        std::string fetch_url = full_url;
        const bool forum_full_retry = forum && known && state_.control_get("forum_full_retry", known->item_id);
        if (forum) {
            const auto conv = known && site.conversation->incremental && !forum_full_retry ?
                state_.conversation(spec.watch_id, key) : std::nullopt;
            auto tail = conv && conv->post_count > 0 ? forum->numbered_tail(url, conv->post_count + 1) : std::nullopt;
            if (tail && state_.has_numbered_posts_through(known->item_id, conv->post_count)) {
                const auto revision = site.media.capture && options_.media_admissions ?
                    options_.media_admissions->thread_revision(spec.record_source, known->item_id + ".p") : "";
                if (revision.empty() || state_.control_get("thread_media_revision", known->item_id) == revision)
                    fetch_url = std::move(*tail);
            }
        } else if (known && !document_refresh && !discord_refresh && !publisher_link_refresh && !plain_link_refresh &&
                   !site.media.capture && !site.render_html && !discovery_refresh &&
                   (spec.record_source != "discord" || discord_has_validator(state_, spec, key, fetch_url, *known)) &&
                   (!spec.publisher_articles || publisher_discovery.str("validator_binding") == binding)) {
            if (!known->etag.empty()) headers.emplace_back("If-None-Match", known->etag);
            if (!known->last_modified.empty()) headers.emplace_back("If-Modified-Since", known->last_modified);
        }
        if (!reserve_publisher_request(run, site, false)) break;
        if (paginated_comments) state_.control_set(publisher_comment_turn, site.site_id, "comments");
        ++fetched;
        if (growth != grown.end()) {
            run.count(site, "growth_reads");
            json::Value pending = json::Value::object();
            pending.set("url", growth->second.url);
            pending.set("listed", growth->second.listed);
            pending.set("attempted_at", pacer_.now());
            state_.control_set("forum_growth:" + spec.watch_id, key, json::dump(pending));
        }
        if (index) state_.attempt_index_link(spec.watch_id, site.site_id, raw_url, pacer_.now());
        if (watch_lead) state_.attempt_watch_lead(spec.watch_id, site.site_id, raw_url, pacer_.now());
        if (spec.publisher_articles) state_.attempt_publisher_lead(spec.watch_id, site.site_id, raw_url, pacer_.now());
        Got got = get(run, site, fetch_url, headers, false, nullptr, 0, nullptr, {}, false, /*item=*/true);
        struct Ending {  // its item is saved, or it is known why there is none
            RunLog* log;
            const std::string& url;
            std::string refused;
            ~Ending() { if (log) log->end_page(url, refused); }
        } ending{run.log.get(), fetch_url, ""};
        if (!got.ok) { complete = false; continue; }
        // Forum reads are unconditional. An incomplete response must leave the saved prefix and revisit due.
        if (got.response.status == 304 && known && !forum && !publisher_link_refresh && !discord_refresh && !discovery_refresh &&
            ((!plain_articles && !spec.publisher_articles && spec.record_source != "discord") ||
             (!headers.empty() && !got.response.truncated && direct_response(got.response, fetch_url)))) {
            state_.touch_item(spec.watch_id, key, pacer_.now(), revisit);
            finish_lead();
            std::lock_guard<std::mutex> g(run.mu);
            run.unchanged += 1;
            continue;
        }
        if (got.response.status != 200 ||
            ((forum || spec.publisher_articles || spec.record_source == "discord" || index || watch_lead ||
              discovery_refresh || plain_link_refresh) &&
             got.response.truncated)) {
            if (got.response.status == 404 || got.response.status == 410) {
                if (forum && fetch_url != full_url) {
                    // A missing numbered view does not settle the canonical thread or spend another request in this run.
                    state_.control_set("forum_full_retry", known->item_id, "1");
                    complete = false;
                } else {
                    if (growth != grown.end()) finish_forum_growth(spec, growth->second);
                    if (ptt_retry_seconds > 0 && revisit && direct_response(got.response, fetch_url))
                        state_.control_set(ptt_retry_scope, key, json::dump(json::Value(pacer_.now() + ptt_retry_seconds)));
                    finish_lead();
                }
            } else complete = false;
            run.refuse(fetch_url, "item_unavailable", got.response.truncated ? "item exceeded the response limit" :
                       "HTTP " + std::to_string(got.response.status));
            continue;
        }
        if (const auto type = got.response.content_type(); !site.content_types.empty() &&
            std::find(site.content_types.begin(), site.content_types.end(), type) == site.content_types.end()) {
            run.refuse(fetch_url, "content_type_unwanted", type.empty() ? "no content type" : type);
            ending.refused = "content_type_unwanted";
            // Remembered, so the same file is not downloaded again on every run.
            if (known) state_.touch_item(spec.watch_id, key, pacer_.now(), revisit);
            else state_.save_item(spec.watch_id, key, item_identity(spec, key), url, "", "", "unwanted_type:" + type, 0, pacer_.now(), true, revisit);
            finish_lead();
            continue;
        }
        try {
            if (site.discord_messages) {
                if (!emit_discord_messages(run, site, key, known, revisit, url, got, discord_messages_emitted)) {
                    complete = false;
                    if (watch_lead) continue;
                }
            } else if (forum) {
                // A thread first read for its growth delivers only what came after the count it was known by.
                const auto counted = growth != grown.end() && !state_.conversation(spec.watch_id, key) ?
                    state_.control_get("forum_listed:" + spec.watch_id, key) : std::nullopt;
                emit_conversation(run, site, *forum, key, known, revisit, url, got.response, got, index,
                                  counted ? std::stoi(*counted) : 0);
                if (growth != grown.end()) finish_forum_growth(spec, growth->second);
                if (forum_full_retry) state_.control_erase("forum_full_retry", known->item_id);
                if (ptt_retry_seconds > 0 && known) state_.control_erase(ptt_retry_scope, key);
            } else emit_page(run, site, key, known, revisit, url, link_text, got.response, got, index, nullptr,
                             date_text, publisher_link_refresh, &publisher_comments_room);
            // The item's state and outbox have committed before the frontier is acknowledged.
            if (!spec.publisher_articles) finish_lead();
        } catch (const BlockedPage&) {
            complete = false;
            ending.refused = "blocked";
        } catch (const std::exception& e) {
            complete = false;
            ending.refused = "extraction_failed";
            run.refuse(fetch_url, "extraction_failed", e.what());
        }
        bool large;
        {
            std::lock_guard<std::mutex> g(run.mu);
            large = run.items.size() >= 2000;
        }
        if (large && options_.on_items) flush(run);  // bounded memory inside a busy site too
    }
    if (paginated_comments)
        read_publisher_comment_pages(run, site, publisher_comments_room, publisher_comment_pages_room,
                                     fetched, publisher_comment_pages_room);
    if (has_index)
        run.count(site, "index_links_pending", state_.pending_index_count(spec.watch_id, site.site_id, INT_MAX));
    if (!(options_.cancelled && options_.cancelled())) {
        if (!checkpoints.empty() && complete)
            state_.transaction([&] { for (const auto& checkpoint : checkpoints) checkpoint(); });
        if (index_first) state_.set_index_first(spec.watch_id, site.site_id, !*index_first);
    }
    int api_items = 0, api_pages = 0;
    for (const auto& seed : site.seeds) {
        if (options_.cancelled && options_.cancelled()) break;
        if (seed.kind == "records") emit_records(run, site, seed);
        else if (seed.kind == "api") emit_api(run, site, seed, api_items, api_pages);
        else if (seed.kind == "jetstream") emit_jetstream(run, site, seed);
        else if (seed.kind == "telegram") emit_telegram(run, site, seed);
        else if (seed.kind == "youtube_atom") {
            int emitted = 0;
            int batches = seed.youtube_atom->enrichment ? seed.youtube_atom->enrichment->batches_per_run : 0;
            if (batches) emit_youtube_backlog(run, site, *seed.youtube_atom, emitted, batches);
            if (emitted < site.max_items_per_run) emit_youtube_atom(run, site, seed, emitted, batches);
        }
    }
}

// ── items ──

namespace {

json::Value provenance(const Spec& spec, const Site& site, const void* got_unused, const std::string& user_agent, const std::string& robots,
                       const std::string& terms_id, double fetched_at) {
    json::Value p = json::Value::object();
    p.set("collector", kCollector);
    p.set("version", kVersion);
    p.set("fetched_at", utc_iso(fetched_at));
    p.set("user_agent", user_agent);
    p.set("rate", json::Value(site.pace.value_or(spec.pace).rate()));
    p.set("robots", robots);
    p.set("terms_decision_id", terms_id);
    (void)got_unused;
    return p;
}

json::Value http_record(const Response& r, const std::string& charset, const std::string& body_sha = {},
                        const IndexLink* index = nullptr) {
    json::Value rec = json::Value::object();
    json::Value http = json::Value::object();
    http.set("status", r.status);
    http.set("content_type", r.content_type());
    if (!charset.empty()) http.set("charset", charset);
    http.set("etag", r.header("etag"));
    http.set("last_modified", r.header("last-modified"));
    http.set("request_url", r.url);
    http.set("final_url", r.final_url);
    json::Value headers = json::Value::object();
    for (const auto* name : {"content-type", "cache-control", "vary", "etag", "last-modified", "retry-after"})
        if (auto found = r.headers.find(name); found != r.headers.end())
            headers.set(name, found->second);
    if (headers.size()) http.set("headers", std::move(headers));
    if (r.headers.count("set-cookie") || r.headers.count("content-security-policy") ||
        r.headers.count("content-security-policy-report-only"))
        http.set("needs_incumbent_http", true);
    json::Value hops = json::Value::array();
    for (const auto& h : r.hops) hops.push(h);
    http.set("hops", hops);
    if (r.truncated) http.set("truncated", true);
    rec.set("http", http);
    json::Value raw = json::Value::object();
    raw.set("sha256", body_sha.empty() ? sha256_hex(r.body) : body_sha);
    raw.set("bytes", static_cast<long long>(r.body.size()));
    rec.set("raw", raw);
    if (!r.browser_evidence.empty()) {
        // The person's browser showed this page; these are its document's bytes, not an HTTP body.
        http.set("source", "attended_browser");
        rec.set("http", http);
        rec.set("attended_browser", json::parse(r.browser_evidence));
    }
    if (!r.session.empty()) {
        auto names = json::Value::array();
        for (const auto& name : r.session) names.push(name);
        rec.set("session", std::move(names));
    }
    if (index) {
        auto discovery = json::Value::object();
        discovery.set("pointer_url", index->pointer_url);
        discovery.set("file_url", index->file_url);
        discovery.set("file_sha256", index->file_sha256);
        discovery.set("discovered_at", utc_iso(index->discovered_at));
        rec.set("index_discovery", std::move(discovery));
    }
    return rec;
}

std::string bcp47(const std::string& language) { return language == "und" ? "" : language; }

void append_worker_links(Extracted& article, const json::Value& result) {
    const auto* listed = result.find("links");
    if (!listed || !listed->is_array()) return;
    std::vector<std::string> candidates;
    for (const auto& link : listed->as_array()) {
        if (link.is_string()) candidates.push_back(link.as_string());
        if (candidates.size() == 200) break;
    }
    append_http_links(article.links, candidates, 200);
}

bool resumed_html_comments_missing(const PublisherCommentPage& page, State& state,
                                    const std::string& cursor_scope, const std::string& cursor_key) {
    return !page.structured && page.rows.empty() && state.control_get(cursor_scope, cursor_key).has_value();
}

}  // namespace

void Runner::emit_page(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known, bool revisit,
                       const std::string& url, const std::string& link_text, const Response& response, const Got& got,
                       const IndexLink* index, const GroundedPage* grounding, const std::string& date_hint,
                       bool publisher_link_refresh, int* publisher_comments_room) {
    std::string charset;
    decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
    const bool docx = response.content_type() == "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
    const bool document = !site.document_config_sha256.empty() &&
                          (docx || publisher_pdf(response.body, response.content_type()));
    auto read_document = [&](Extracted& extracted) {
        const bool own = options_.documents && options_.documents->digest() == site.document_config_sha256;
        Worker* worker = options_.worker;
        if (!own && (!worker || !worker->supports("read_document"))) throw std::runtime_error("offline document worker is unavailable");
        if (response.truncated || response.body.size() > 32 * 1024 * 1024)
            throw std::runtime_error("document exceeds worker input limit");
        auto args = json::Value::object();
        args.set("body_b64", base64_encode(response.body));
        args.set("source_sha256", raw.sha256);
        args.set("url", response.url);
        args.set("final_url", response.final_url);
        args.set("status", response.status);
        auto content_type = response.header("content-type");
        if (content_type.empty()) content_type = "application/octet-stream";
        args.set("content_type", content_type);
        args.set("config_digest", site.document_config_sha256);
        const auto result = own ? options_.documents->read({response.final_url, content_type, response.body}, options_.cancelled)
                                : run.call_worker(*worker, "read_document", std::move(args), 0, options_.cancelled);
        const auto* evidence = result.find("document_parse");
        auto text = result.str("text");
        auto title = result.str("title");
        auto pipeline = evidence ? evidence->str("pipeline") : "";
        if (!evidence || !evidence->is_object() || py_strip(text).empty() || py_strip(title).empty() ||
            (evidence->str("schema") != "chimera.document-parse/1" && evidence->str("schema") != "chimera.document-parse/2") ||
            evidence->str("source_sha256") != raw.sha256 || evidence->str("source_url") != response.final_url ||
            evidence->str("text_sha256") != sha256_hex(text) || evidence->str("config_digest") != site.document_config_sha256 ||
            (docx ? pipeline != "docx" : pipeline != "native" && pipeline != "standard"))
            throw std::runtime_error("offline document evidence does not match the acquired response");
        extracted.body = std::move(text);
        extracted.title = std::move(title);
        extracted.language = site.extraction.language.empty() ? result.str("language") : site.extraction.language;
        extracted.language_source = !site.extraction.language.empty() ? "declared" :
            !bcp47(extracted.language).empty() ? "detected" : "undetermined";
        extracted.method = "document_worker";
        if (run.spec.record_source != "ptt") append_worker_links(extracted, result);
        return *evidence;
    };
    if (!document && !publisher_pdf(response.body, response.content_type())) {
        if (const auto kind = binary_kind(response.body, response.header("content-type")); !kind.empty()) {
            const auto why = "the address holds " + kind + ", not a page" +
                (starts_with(kind, "a Word") && site.document_config_sha256.empty() ? "; document_config_sha256 names the document reader for it" : "");
            if (run.spec.publisher_articles) throw std::runtime_error(why);
            run.refuse(url, "binary_document", why);
            // Remembered without a version, so it is not downloaded again on every run.
            if (known && known->version) state_.touch_item(run.spec.watch_id, key, pacer_.now(), revisit);
            else state_.save_item(run.spec.watch_id, key, item_identity(run.spec, key), url, response.header("etag"),
                                  response.header("last-modified"), "binary:" + raw.sha256, 0, pacer_.now(), true, revisit);
            return;
        }
    }
    if (!run.spec.publisher_articles) {
        const bool drifted = site.extraction.selector_miss_limit &&
            selector_health(state_, run.spec.watch_id, site).set_aside;
        const auto& extraction = site.extraction;
        const auto prints = "field_prints:" + run.spec.watch_id;
        const auto print_key = [&](const std::string& field) { return site.site_id + ":" + field; };
        const FieldMemory memory{
            [&](const std::string& field) -> std::optional<json::Value> {
                const auto held = state_.control_get(prints, print_key(field));
                return held ? std::optional(json::parse(*held)) : std::nullopt;
            },
            [&](const std::string& field, const json::Value& print) {
                const auto held = state_.control_get(prints, print_key(field));
                const auto place = [](json::Value one) { one.erase("text"); one.erase("parent_text"); return json::dump(one); };
                // Every page has its own words; only a change of place is worth a write.
                if (!held || place(json::parse(*held)) != place(print)) state_.control_set(prints, print_key(field), json::dump(print));
            }};
        const auto* fields = extraction.relocate_min_percent ? &memory : nullptr;
        const auto& zone = extraction.timezone;
        const bool has_feed = std::any_of(site.seeds.begin(), site.seeds.end(),
                                          [](const auto& seed) { return seed.lists_entries(); });
        std::string published_hint = date_hint;
        std::function<void()> remember_date;
        const auto date_scope = publication_discovery_scope(run.spec);
        if (has_feed) {
            // A conditional feed read or a scheduled revisit can omit the original hint.
            if (const auto dated = parse_date(date_hint, zone)) {
                remember_date = [&] { state_.control_set(date_scope, key, published_hint); };
            } else if (known) {
                published_hint = state_.control_get(date_scope, key).value_or(date_hint);
            }
        }
        Extracted ex;
        std::optional<EventRecord> event;
        if (document) {
            ex.published = parse_date(link_text, zone);
            if (!ex.published) ex.published = parse_date(published_hint, zone);
            if (!ex.published) ex.published = date_in_url(response.final_url, zone);
            event.emplace();
            event->provider = json::Value::object();
            event->provider.set("document_parse", read_document(ex));
        } else if (renders(site, response)) {
            const auto rendered = render_page(run, site, response);
            ex = pages_->item(run.spec, site, {rendered.html, "text/html; charset=utf-8", response.final_url, link_text, published_hint, drifted}, fields);
            event.emplace();
            event->provider = json::Value::object();
            event->provider.set("render", rendered.evidence);
        } else {
            ex = pages_->item(run.spec, site, {response.body, response.header("content-type"), response.final_url, link_text, published_hint, drifted}, fields);
        }
        if (drifted) {
            if (ex.reading.is_object()) ex.reading.set("selectors_set_aside", true);
        } else if (ex.method == "selectors" || ex.method == "generic") note_selectors(run, site, url, ex);
        std::function<void()> checkpoint = remember_date;
        if (plain_article_source(run.spec)) checkpoint = [&] {
            if (remember_date) remember_date();
            const auto scope = "article_validators:" + run.spec.watch_id;
            const auto prior = state_.control_get(scope, key);
            const auto accepted = state_.item(run.spec.watch_id, key);
            const auto binding = accepted && !response.truncated && direct_response(response, url) ?
                article_validator_binding(url, *accepted) : "";
            if (!binding.empty() && prior != binding) state_.control_set(scope, key, binding);
            else if (binding.empty() && prior) state_.control_erase(scope, key);
        };
        emit_extracted(run, site, key, known, revisit, url, link_text, got, std::move(ex), raw, charset,
                       event ? &*event : nullptr, index, grounding, checkpoint);
        return;
    }
    EventRecord event;
    event.item_id = publisher_url(url);
    auto final_url = publisher_url(response.final_url);
    if (event.item_id.empty() || final_url.empty()) throw std::runtime_error("publisher URL is invalid");
    event.community = json::Value::object();
    event.community.set("id", site.site_id);
    event.community.set("name", site.site_id);
    event.community.set("kind", "outlet");
    event.provider = json::Value::object();
    event.provider.set("discovery_url", event.item_id);
    const auto discovery_scope = publication_discovery_scope(run.spec);
    auto previous = state_.control_get(discovery_scope, key);
    auto discovery = previous ? json::parse(*previous) : json::Value::object();
    if (!link_text.empty()) discovery.set("title", link_text);
    if (publisher_date(date_hint)) discovery.set("published", date_hint);
    auto title = discovery.str("title"), published = discovery.str("published");
    event.provider.set("discovery_published_at", published);
    PublisherPage page;
    auto& article = page.article;
    if (document) {
        event.provider.set("document_parse", read_document(article));
        article.published = publisher_date(published);
    } else if (publisher_pdf(response.body, response.content_type())) {
        Worker* worker = options_.worker;
        if (!worker || !worker->supports("publisher_pdf")) throw std::runtime_error("publisher PDF reader is unavailable");
        if (response.body.size() > 32 * 1024 * 1024) throw std::runtime_error("publisher PDF exceeds worker input limit");
        auto args = json::Value::object();
        args.set("body_b64", base64_encode(response.body));
        auto result = run.call_worker(*worker, "publisher_pdf", std::move(args), 0, options_.cancelled);
        article.body = result.str("text");
        if (run.spec.record_source != "ptt") append_worker_links(article, result);
        article.title = result.str("title", title);
        article.language = result.str("language", site.extraction.language);
        article.language_source = article.language.empty() ? "undetermined" : "declared";
        article.published = publisher_date(published);
        article.method = "publisher_pdf";
        if (auto* detail = result.find("extraction")) event.provider.set("extraction", *detail);
    } else if (renders(site, response)) {
        const auto rendered = render_page(run, site, response);
        page = pages_->article(run.spec, site, {rendered.html, "text/html; charset=utf-8", final_url, title, published});
        article.method = "publisher_rendered_html";
        // A reader change is evidence even when article text and links are stable.
        event.revision = json::dump(json::Array{rendered.evidence.str("config_digest"),
                                                rendered.evidence.str("browser_sha256"),
                                                rendered.evidence.str("driver_revision")});
        event.provider.set("render", rendered.evidence);
    } else {
        page = pages_->article(run.spec, site, {response.body, response.header("content-type"), final_url, title, published});
    }
    if (!document && article.method != "publisher_pdf") note_selectors(run, site, url, article);
    if (article.body.empty()) throw std::runtime_error("publisher article has no complete text");
    event.language = bcp47(article.language);
    if (!article.author.empty()) {
        event.author = json::Value::object();
        event.author.set("name", article.author);
    }
    const bool direct = direct_response(response, event.item_id);
    auto checkpoint_discovery = [&] {
        if (direct) {
            // Bind conditional reads to the accepted article version and the observed validators.
            const auto accepted = state_.item(run.spec.watch_id, key);
            if (accepted)
                discovery.set("validator_binding", article_validator_binding(event.item_id, *accepted));
        } else discovery.erase("validator_binding");
        state_.control_set(discovery_scope, key, canonical_bytes(discovery));
    };
    const auto cursor_scope = "publisher_comment_cursor:" + run.spec.watch_id;
    const bool missing_inline_comments = site.publisher_comments && publisher_comments_room &&
        (article.method == "publisher_html" || article.method == "publisher_rendered_html") &&
        resumed_html_comments_missing(page.comments, state_, cursor_scope, key);
    const bool has_comments = publisher_comments_room &&
        (missing_inline_comments || !page.comments.rows.empty() || !page.comments.next.empty());
    event.defer_validators = has_comments || !direct;
    // Keep the discovery URL as the checkpoint target even when the publisher redirects it.
    emit_extracted(run, site, key, known, revisit && !has_comments, final_url, link_text, got, std::move(article), raw,
                   charset, &event, index,
                   grounding, [&] {
                       checkpoint_discovery();
                       if (!has_comments) state_.finish_publisher_lead(run.spec.watch_id, site.site_id, event.item_id);
                       if (publisher_link_refresh)
                           state_.control_set("publisher_links_checked:" + run.spec.watch_id, key, "1");
                   }, publisher_link_refresh);
    if (page.comments.ambiguous_next) run.refuse(final_url, "publisher_comment_pagination_ambiguous");
    if (page.comments.next_out_of_scope) run.refuse(final_url, "publisher_comment_next_out_of_scope");
    if (missing_inline_comments) {
        run.refuse(final_url, "publisher_comment_page_unavailable", "resumed HTML page did not contain mapped comments");
        return;
    }
    if (!has_comments) {
        if (page.comments.unreadable) run.count(site, "publisher_comments_unreadable", page.comments.unreadable);
        return;
    }
    if (!emit_publisher_comments(run, site, got, raw, charset, event, final_url,
                                 key, page.comments, *publisher_comments_room)) return;
    bool queued = true;
    state_.transaction([&] {
        if (!page.comments.next.empty()) {
            auto progress = json::Value::object();
            progress.set("root", final_url);
            progress.set("entry", page.comments.next);
            progress.set("next", page.comments.next);
            progress.set("revision", site.publisher_comments->revision);
            progress.set("visited", json::Value::array());
            const auto now = now_seconds();
            if (!site.publisher_comments->revisit_after_seconds.empty() && options_.page_namespace.empty() &&
                !options_.watch_request_max_items) {
                progress.set("started_at", known ? std::min(now, known->first_seen) : now);
            }
            const auto result = state_.queue_publisher_comment_page(run.spec.watch_id + ":" + site.site_id,
                                                                     event.item_id, std::move(progress), now,
                                                                     cursor_scope, key + "\n");
            if (!result.admitted) {
                queued = false;
                return;
            }
            if (!result.replaced_page.empty())
                state_.control_erase(cursor_scope, key + "\n" + sha256_hex(result.replaced_page));
        }
        state_.control_erase(cursor_scope, key);
        if (direct && !event.provider.has("render")) {
            state_.set_item_validators(run.spec.watch_id, key, response.header("etag"), response.header("last-modified"));
            checkpoint_discovery();
        }
        if (revisit) state_.touch_item(run.spec.watch_id, key, pacer_.now(), true);
        state_.finish_publisher_lead(run.spec.watch_id, site.site_id, event.item_id);
    });
    if (!queued) run.count(site, "publisher_comment_frontier_full");
}

static std::string publisher_comment_cursor_scope(const std::string& watch, long long retained_id) {
    if (retained_id) return "publisher_comment_retained_cursor:" + watch + ":" + std::to_string(retained_id);
    return "publisher_comment_cursor:" + watch;
}

bool Runner::emit_publisher_comments(Run& run, const Site& site, const Got& got, const RawBody& raw,
                                     const std::string& charset, const EventRecord& article, const std::string& root,
                                     const std::string& cursor_key, PublisherCommentPage& page, int& room, long long retained_id) {
    const auto& spec = run.spec;
    const auto watch = publisher_comment_state_watch(spec.watch_id);
    const auto host = public_http_host(root);
    const auto fetched_url = publisher_url(got.response.final_url);
    const auto cursor_scope = publisher_comment_cursor_scope(spec.watch_id, retained_id);
    const auto structured_observation = "publisher_comment_structured:" + spec.watch_id;
    if (page.unreadable) run.count(site, "publisher_comments_unreadable", page.unreadable);
    std::map<std::string, int> counts;
    for (const auto& comment : page.rows) ++counts[comment.id];
    if (auto cursor = state_.control_get(cursor_scope, cursor_key); cursor && !cursor->empty() && counts[*cursor] == 1) {
        const auto processed = std::find_if(page.rows.begin(), page.rows.end(),
                                            [&](const auto& comment) { return comment.id == *cursor; });
        std::rotate(page.rows.begin(), std::next(processed), page.rows.end());
    }
    const int initial_room = room;
    bool complete = true;
    for (auto& comment : page.rows) {
        if (counts[comment.id] != 1) {
            run.count(site, "publisher_comment_id_ambiguous");
            continue;
        }
        EventRecord event;
        event.item_id = publisher_comment_id(spec.record_source, article.item_id, comment.id);
        if (options_.cancelled && options_.cancelled()) {
            run.count(site, "publisher_comments_deferred");
            complete = false;
            break;
        }
        // The article can repeat a preview of a comment already observed in the configured JSON feed.
        if (site.publisher_comments->json && !page.structured && state_.control_get(structured_observation, event.item_id)) {
            state_.control_set(cursor_scope, cursor_key, comment.id);
            continue;
        }
        const auto known = state_.item(watch, event.item_id);
        if (retained_id && known) {
            // A superseded entry can still carry missing replies. Prefer observations from the current entry.
            state_.control_set(cursor_scope, cursor_key, comment.id);
            continue;
        }
        event.item_kind = "comment";
        event.collected_via = "comments";
        event.community = article.community;
        event.thread = json::Value::object();
        event.thread.set("post_id", event.item_id);
        event.thread.set("root_id", article.item_id);
        event.provider = json::Value::object();
        event.provider.set("publisher_comment_id", comment.id);
        if (!comment.reply_id.empty()) {
            event.thread.set("parent_id", publisher_comment_id(spec.record_source, article.item_id, comment.reply_id));
            event.thread.set("post_kind", "reply");
            event.provider.set("publisher_parent_id", comment.reply_id);
        }
        if (!comment.author_id.empty() || !comment.author_name.empty()) {
            event.author = json::Value::object();
            event.author.set("scope", host.find(':') == std::string::npos ? host : "publisher-" + sha256_hex(host));
            if (!comment.author_id.empty()) event.author.set("id", comment.author_id);
            if (!comment.author_name.empty()) event.author.set("name", comment.author_name);
        }
        if (const auto* render = article.provider.find("render")) {
            event.provider.set("render", *render);
            event.revision = article.revision;
        }
        comment.content.method = page.structured ? "publisher_comment_json" : "publisher_comment_html";
        const auto target = publisher_url(comment.permalink);
        const bool explicit_link = is_authored_http_url(comment.permalink) && (target == root || target == fetched_url);
        auto permalink = explicit_link ? comment.permalink : root;
        if (known && known->url != root && is_authored_http_url(known->url)) {
            const auto previous = publisher_url(known->url);
            // A duplicate on another continuation should not replace a saved permalink.
            const bool keep_previous = !explicit_link || (target != root && target != previous);
            if (keep_previous && (previous == root || publisher_comment_page_allowed(site, root, previous)))
                permalink = known->url;
        }
        std::optional<bool> admitted;
        const auto reserve_delivery = [&] {
            admitted = room > 0 && (!options_.article_delivery_room || options_.article_delivery_room() > 0) &&
                reserve_request_item(run.run_id, event.item_id);
            return *admitted;
        };
        if (emit_extracted(run, site, event.item_id, known, false, permalink, "", got, std::move(comment.content),
                           raw, charset, &event, nullptr, nullptr, [&] {
                               state_.control_set(cursor_scope, cursor_key, comment.id);
                               if (page.structured)
                                   state_.control_set(structured_observation, event.item_id, "1");
                               if (options_.resumable_run && admitted.value_or(false))
                                   checkpoint_publisher_comment_budget(state_, "publisher_comment_items:" + spec.watch_id,
                                       site.site_id, run.run_id, site.publisher_comments->items_per_run - room + 1);
                           }, false, reserve_delivery)) --room;
        if (admitted == false) {
            run.count(site, "publisher_comments_deferred");
            complete = false;
            break;
        }
    }
    if (room != initial_room && !options_.stage_items) {
        std::lock_guard<std::mutex> guard(run.mu);
        run.raw.push_back(raw);
    }
    return complete;
}

void Runner::read_publisher_comment_pages(Run& run, const Site& site, int& item_room, int& page_room,
                                          int& requested, int attempts) {
    const auto& spec = run.spec;
    const auto& plan = *site.publisher_comments;
    std::optional<Site> anonymous;
    if (plan.json) {
        anonymous = site;
        anonymous->cookies.clear();
        if (!plan.json->host.empty()) anonymous->hosts = {plan.json->host};
        if (!plan.json->terms_decision.empty()) anonymous->terms_decision = plan.json->terms_decision;
    }
    const auto scope = spec.watch_id + ":" + site.site_id;
    const auto items_available = [&] {
        return item_room > 0 && (!options_.article_delivery_room || options_.article_delivery_room() > 0);
    };
    const PublisherScope article_scope(site);
    int examined = 0;
    while (items_available() && page_room > 0 && attempts > 0 && requested < site.max_items_per_run &&
           !(options_.cancelled && options_.cancelled()) && examined++ < plan.pages_per_run + 64) {
        const auto jobs = state_.due_publisher_comment_pages(scope, now_seconds(), 1);
        if (jobs.empty()) return;
        const auto& [article_id, saved, retained_id] = jobs.front();
        const auto cursor_scope = publisher_comment_cursor_scope(spec.watch_id, retained_id);
        auto progress = json::parse(saved);
        const auto root = progress.str("root"), url = progress.str("next");
        const auto cursor = publisher_item_key(site, article_id) + "\n" + sha256_hex(url);
        const auto allows_page = [&](const std::string& candidate) {
            return publisher_comment_page_allowed(site, root, candidate);
        };
        const auto postpone = [&] {
            state_.save_publisher_comment_page(scope, article_id, saved, now_seconds() + 30, retained_id);
        };
        const auto defer_after_page_failure = [&] {
            const auto replacement = progress.str("replacement_entry");
            if (retained_id || replacement.empty() || !allows_page(replacement) ||
                (options_.cancelled && options_.cancelled())) {
                postpone();
                return;
            }
            long long parked = 0;
            const auto now = now_seconds();
            state_.transaction([&] {
                auto previous = json::parse(saved);
                previous.erase("replacement_entry");
                parked = state_.retain_publisher_comment_page(scope, article_id, json::dump(previous), now + 30);
                if (!parked) return;
                if (const auto offset = state_.control_get(cursor_scope, cursor)) {
                    state_.control_set(publisher_comment_cursor_scope(spec.watch_id, parked), cursor, *offset);
                    state_.control_erase(cursor_scope, cursor);
                }
                progress.set("entry", replacement);
                progress.set("next", replacement);
                progress.set("visited", json::Value::array());
                progress.erase("replacement_entry");
                state_.save_publisher_comment_page(scope, article_id, json::dump(progress), now);
            });
            if (parked) run.count(site, "publisher_comment_scan_retained");
            else postpone();
        };
        const auto finish = [&](bool reschedule) {
            if (retained_id) {
                state_.transaction([&] {
                    state_.control_erase(cursor_scope, cursor);
                    state_.finish_publisher_comment_pages(scope, article_id, retained_id);
                });
                return;
            }
            auto entry = progress.str("entry");
            const auto replacement = progress.str("replacement_entry");
            const bool adopt = progress.str("revision") == plan.revision && !replacement.empty() &&
                allows_page(replacement);
            const auto* started_at = progress.find("started_at");
            std::optional<double> due;
            if (adopt) {
                entry = replacement;
                due = now_seconds();
            } else if (reschedule && !entry.empty() && started_at && started_at->is_number() && allows_page(entry)) {
                const auto start = started_at->as_number();
                const auto& offsets = plan.revisit_after_seconds;
                const auto next = std::upper_bound(offsets.begin(), offsets.end(), now_seconds() - start);
                if (next != offsets.end()) due = start + *next;
            }
            if (due) {
                progress.set("entry", entry);
                progress.set("next", entry);
                progress.set("visited", json::Value::array());
                progress.erase("replacement_entry");
            }
            state_.transaction([&] {
                state_.control_erase(cursor_scope, cursor);
                if (due) state_.save_publisher_comment_page(scope, article_id, json::dump(progress), *due);
                else state_.finish_publisher_comment_pages(scope, article_id);
            });
            if (adopt) run.count(site, "publisher_comment_entry_adopted");
            else if (due) run.count(site, "publisher_comment_revisit_scheduled");
        };
        if (progress.str("revision") != plan.revision || !allows_page(url)) {
            finish(false);
            run.count(site, "publisher_comment_scope_changed");
            continue;
        }
        if (!article_scope.article(article_id) || !article_scope.discovery(root)) {
            postpone();
            continue;
        }
        const auto article_gate = decisions_.gate(spec.record_source, public_http_host(root), site.terms_decision);
        if (!article_gate.ok) {
            run.refuse(root, "publisher_comment_article_unadmitted", article_gate.code);
            postpone();
            continue;
        }
        if (!reserve_publisher_request(run, site, false)) return;
        state_.control_set("publisher_comment_turn:" + spec.watch_id, site.site_id, "article");
        ++requested;
        --page_room;
        --attempts;
        if (options_.resumable_run)
            checkpoint_publisher_comment_budget(state_, "publisher_comment_pages:" + spec.watch_id,
                site.site_id, run.run_id, plan.pages_per_run - page_room);
        const auto got = get(run, anonymous ? *anonymous : site, url, {}, false, nullptr, 0, nullptr, allows_page);
        const auto& response = got.response;
        if (!got.ok) { defer_after_page_failure(); continue; }
        if (response.status == 404 || response.status == 410) {
            finish(true);
            run.refuse(url, "publisher_comment_page_unavailable", "HTTP " + std::to_string(response.status));
            continue;
        }
        const auto type = response.content_type();
        const bool json_type = type == "application/json" || type == "text/json" ||
                               (starts_with(type, "application/") && ends_with(type, "+json"));
        const bool jsonp_type = type == "application/javascript" || type == "text/javascript" || type == "application/x-javascript";
        const bool eligible_type = plan.json ? json_type || (plan.json->format == "jsonp" && jsonp_type) :
            type == "text/html" || type == "application/xhtml+xml";
        if (response.status != 200 || response.truncated || !eligible_type) {
            run.refuse(url, "publisher_comment_page_unavailable", plan.json ? "expected a complete structured response" :
                       "expected a complete HTML response");
            defer_after_page_failure();
            continue;
        }
        const auto final_url = publisher_url(response.final_url);
        auto& visited = progress.find("visited")->as_array();
        const auto contains = [&](const std::string& target) {
            return std::find(visited.begin(), visited.end(), json::Value(sha256_hex(target))) != visited.end();
        };
        if (contains(final_url)) {
            run.refuse(url, "publisher_comment_pagination_cycle");
            finish(true);
            continue;
        }
        EventRecord article;
        article.item_id = article_id;
        article.community = json::Value::object();
        article.community.set("id", site.site_id);
        article.community.set("name", site.site_id);
        article.community.set("kind", "outlet");
        article.provider = json::Value::object();
        try {
            std::string charset;
            PublisherCommentPage page;
            if (plan.json) {
                charset = "utf-8";
                page = pages_->comments(spec, site, response.body, "", root, final_url);
            } else if (site.render_html && (!site.render_when_needed || asks_for_javascript(response.body))) {
                decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
                auto rendered = render_page(run, site, response);
                article.revision = json::dump(json::Array{rendered.evidence.str("config_digest"),
                    rendered.evidence.str("browser_sha256"), rendered.evidence.str("driver_revision")});
                article.provider.set("render", std::move(rendered.evidence));
                page = pages_->comments(spec, site, rendered.html, "text/html; charset=utf-8", root, final_url);
            } else {
                decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
                page = pages_->comments(spec, site, response.body, response.header("content-type"), root, final_url);
            }
            if (resumed_html_comments_missing(page, state_, cursor_scope, cursor)) {
                run.refuse(url, "publisher_comment_page_unavailable", "resumed HTML page did not contain mapped comments");
                defer_after_page_failure();
                continue;
            }
            const RawBody raw{sha256_hex(response.body), type, response.body, spec.record_source};
            if (!emit_publisher_comments(run, site, got, raw, charset, article, root, cursor, page, item_room, retained_id)) return;
            visited.emplace_back(sha256_hex(final_url));
            if (page.ambiguous_next) run.refuse(url, "publisher_comment_pagination_ambiguous");
            if (page.next_out_of_scope) run.refuse(url, "publisher_comment_next_out_of_scope");
            if (!page.next.empty() && contains(page.next)) {
                run.refuse(url, "publisher_comment_pagination_cycle");
                page.next.clear();
            }
            if (!page.next.empty() && visited.size() >= static_cast<size_t>(plan.max_pages_per_thread)) {
                run.refuse(url, "publisher_comment_pagination_limit");
                page.next.clear();
            }
            progress.set("next", page.next);
            if (page.next.empty()) finish(true);
            else state_.transaction([&] {
                state_.control_erase(cursor_scope, cursor);
                state_.save_publisher_comment_page(scope, article_id, json::dump(progress), now_seconds(), retained_id);
            });
            run.count(site, "publisher_comment_pages_read");
        } catch (const BlockedPage&) {
            defer_after_page_failure();
        } catch (const std::exception& e) {
            run.refuse(url, "publisher_comment_extraction_failed", e.what());
            defer_after_page_failure();
        }
    }
}

// A main copy still in hand names its copies at once; one already staged does from its next version.
void Runner::name_copy(Run& run, const CopyMatch& copy, const std::string& url) {
    if (options_.stage_items) return;
    for (auto& item : run.items) {
        if (item.str("item_id") != copy.main.item_id) continue;
        auto& provider = *item.find("provider_record");
        if (!provider.has("duplicates")) {
            auto main = json::Value::object();
            main.set("role", "main");
            main.set("copies", json::Value::array());
            provider.set("duplicates", std::move(main));
        }
        auto one = json::Value::object();
        one.set("url", url);
        one.set("reason", copy.reason);
        if (auto* copies = provider.find("duplicates")->find("copies")) copies->push(std::move(one));
        return;
    }
}

// The language a recipe leaves open, and with rules of its own also whether the page or the recipe
// names another one than the text shows. Returns why the worker could not be asked, "" otherwise.
std::string Runner::tell_language(Run& run, const Site& site, const std::string& text, Extracted& ex) {
    const bool open = ex.language_source == "undetermined";
    const auto& rules = site.extraction.detect_language ? site.extraction.detect_language : options_.detect_language;
    const auto declared = open ? ex.page_language : ex.language;
    LanguageGuess guess;
    if (rules && (open || site.extraction.detect_language)) {
        guess = guess_language(text, *rules);
        auto& check = ex.language_check = json::Value::object();
        if (!declared.empty()) check.set("declared", declared);
        check.set("found", guess.language);
        check.set("settled_by", guess.settled_by);
        check.set("confidence", guess.confidence);
        check.set("margin", guess.margin);
        check.set("sample_chars", static_cast<long long>(guess.sample_chars));
        if (open && guess.decided()) {
            ex.language = guess.language;
            ex.language_source = "detected";
        }
    }
    std::string why;
    if (auto* worker = options_.worker; worker && ex.language_source == "undetermined" && worker->supports("detect_language") &&
                                        !(rules && py_len(py_strip(text)) < static_cast<size_t>(rules->min_chars))) {
        try {
            json::Value args = json::Value::object();
            args.set("text", py_prefix(text, 3000));
            const auto found = run.call_worker(*worker, "detect_language", std::move(args), 0, options_.cancelled).str("language");
            const bool asked = !rules || std::find(rules->languages.begin(), rules->languages.end(), split(found, '-').front()) != rules->languages.end();
            if (!found.empty() && found != "und" && asked) {
                ex.language = found;
                ex.language_source = "detected";
                if (rules) {
                    ex.language_check.set("found", found);
                    ex.language_check.set("settled_by", "worker");
                }
            }
        } catch (const std::exception& e) {
            why = e.what();
        }
    }
    if (ex.language_check.is_object()) ex.language_check.set("disagrees", languages_differ(declared, ex.language_check.str("found")));
    return why;
}

bool Runner::emit_extracted(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known,
                            bool revisit, const std::string& url, const std::string& link_text, const Got& got,
                            Extracted ex, const RawBody& raw, const std::string& charset, const EventRecord* event,
                            const IndexLink* index, const GroundedPage* grounding, const std::function<void()>& commit,
                            bool publisher_link_refresh, const std::function<bool()>& reserve_delivery) {
    const Spec& spec = run.spec;
    const Response& response = got.response;
    if (!spec.publisher_articles && ex.method == "link_only" && options_.documents && options_.documents->reads_pdf() &&
        !(options_.worker && options_.worker->supports("pdf_text"))) {
        try {
            const auto result = options_.documents->pdf_text(response.body, options_.cancelled);
            if (auto text = result.str("text"); !text.empty()) {
                ex.body = std::move(text);
                ex.method = "pdf";
                if (!ex.published) ex.published = parse_date(py_prefix(ex.body, 2000), site.extraction.timezone);
            }
            if (spec.record_source != "ptt") append_worker_links(ex, result);
        } catch (const std::exception& e) {
            run.refuse(url, "worker_failed", e.what());
        }
    }
    if (Worker* worker = spec.publisher_articles ? nullptr : options_.worker) {
        try {
            if (ex.method == "link_only" && worker->supports("pdf_text")) {
                json::Value args = json::Value::object();
                args.set("body_b64", base64_encode(response.body));
                auto result = run.call_worker(*worker, "pdf_text", std::move(args), 0, options_.cancelled);
                auto text = result.str("text");
                if (!text.empty()) {
                    ex.body = std::move(text);
                    ex.method = "pdf";
                    if (!ex.published)
                        ex.published = parse_date(py_prefix(ex.body, 2000), site.extraction.timezone);
                }
                if (spec.record_source != "ptt") append_worker_links(ex, result);
            }
        } catch (const std::exception& e) {
            run.refuse(url, "worker_failed", e.what());
        }
    }
    if (!spec.publisher_articles) {
        const auto why = tell_language(run, site, ex.body.empty() ? ex.title : ex.body, ex);
        if (!why.empty()) run.refuse(url, "worker_failed", why);
    }
    std::erase_if(ex.links, [](const auto& link) { return !is_authored_http_url(link); });
    // The extracted and redacted body is the source of literal links.
    if (spec.record_source != "ptt" && (!event || event->provider.has("render") || event->provider.has("document_parse") || spec.publisher_articles ||
                                        ex.method == "api" || ex.method == "records"))
        append_http_links(ex.links, plain_http_links(ex.body), static_cast<size_t>(site.extraction.max_links ? site.extraction.max_links : 200));
    std::string published_at = ex.published ? ex.published->iso : "";
    const bool withdrawn = event && event->withdrawn;
    json::Value links = json::Value::array();
    for (const auto& link : ex.links) links.push(link);
    auto dates = event ? event_fields(*event) : json::Value{};
    std::string digest = observed_content_digest(ex.title, published_at, ex.body, links, dates);
    if (event && (!event->author.is_null() || !event->thread.is_null()))
        digest = sha256_hex(digest + "\n" + canonical_bytes(event->author) + "\n" + canonical_bytes(event->thread));
    if (event && !event->item_id.empty())
        digest = sha256_hex(digest + "\n" + url + "\n" + canonical_bytes(event->community) + "\n" + canonical_bytes(event->media));
    if (event && !event->revision.empty()) digest = sha256_hex(digest + "\n" + event->revision);
    if (event) {
        if (const auto* evidence = event->provider.find("document_parse"))
            digest = sha256_hex(digest + "\n" + canonical_bytes(*evidence));
        if (const auto* parent_key = event->provider.find("api_parent_record_key"))
            digest = sha256_hex(digest + "\n" + canonical_bytes(*parent_key));
    }
    if (event && (!event->language.empty() || !event->place.is_null() || !event->reach.is_null())) {
        auto reach = event->reach;
        reach.erase("captured_at");
        digest = sha256_hex(digest + "\n" + ex.language + "\n" + canonical_bytes(event->place) + "\n" + canonical_bytes(reach));
    }
    if (event && ex.method == "first_alert_http") digest = event->revision;
    if (!ex.media.empty()) digest = media_content_digest(sha256_hex(digest + "\n" + ex.author), ex.media);
    std::string identity;
    if (known) identity = known->item_id;
    else if (event && !event->item_id.empty()) identity = event->item_id;
    else identity = item_identity(spec, key);
    auto pictures_read = json::Value::array();
    auto refs = capture_refs(run, site, identity, digest, published_at, ex.media, ex.language, &pictures_read);
    const bool captured = refs.size() > 0;
    auto version_digest = captured ? sha256_hex(digest + "\n" + canonical_bytes(refs)) : digest;
    if (withdrawn) version_digest = "withdrawn:" + version_digest;
    if (!captured && known && !ex.media.empty() && state_.control_get("media_observation", identity) == digest)
        version_digest = known->content_sha256;
    const bool rendered_publisher = spec.publisher_articles && event && event->provider.has("render");
    // HTTP validators describe the source bytes. Keep the next raw read unconditional if rendering is disabled.
    const bool discord_summary = spec.record_source == "discord" && !event;
    const bool defer_validators = rendered_publisher || (event && event->defer_validators) ||
        (discord_summary && !direct_response(response, url));
    std::string etag = defer_validators ? "" : response.header("etag");
    std::string modified = defer_validators ? "" : response.header("last-modified");
    double now = pacer_.now();
    const double fetched_at = event ? event->fetched_at.value_or(now) : now;
    const bool matches_youtube = known && event && spec.record_source == "youtube" &&
        (starts_with(known->content_sha256, "youtube-comment:") || starts_with(known->content_sha256, "youtube-video:")) &&
        (!event->item_id.empty() && known->content_sha256 == youtube_legacy_fingerprint(*event));
    const bool matches_bluesky = known && event && ex.method == "jetstream" &&
        starts_with(known->content_sha256, "bluesky:") &&
        known->content_sha256 == "bluesky:" + bluesky_writer_digest(*event);
    const bool matches_telegram = known && event && ex.method == "telegram" &&
        known->content_sha256 == "telegram:" + event->revision;
    // The incumbent fingerprint covers article text. Native links and pinned parse evidence
    // need a delivery even when that fingerprint still matches.
    const bool matches_publisher = known && spec.publisher_articles && ex.method != "document_worker" &&
        !rendered_publisher && ex.links.empty() &&
        starts_with(known->content_sha256, "publisher:") &&
        known->content_sha256 == "publisher:" + publisher_legacy_digest(url, ex.title, ex.body, bcp47(ex.language),
                                                                       published_at, ex.author);
    const bool publisher_comment = publisher_comment_method(ex.method);
    const auto state_watch = ex.method == "jetstream" ? bluesky_state_watch(spec, site) :
        publisher_comment ? publisher_comment_state_watch(spec.watch_id) : spec.watch_id;
    const auto& state_url = spec.publisher_articles && event && !publisher_comment ? event->item_id : url;
    std::string link_scope;
    bool authored_links_changed = false;
    if (event && event->authored_links_revision) {
        // Keep the incumbent digest available for rollback. Feed base changes
        // can alter an authored destination without changing the entry XML.
        link_scope = "first_alert_authored_links:" + state_watch;
        authored_links_changed = state_.control_get(link_scope, key).value_or("") != *event->authored_links_revision;
    }
    auto checkpoint = [&] {
        if (!publisher_comment && !site.document_config_sha256.empty())
            state_.control_set("document_policy:" + state_watch, key, site.document_config_sha256);
        if (discord_summary) save_discord_validator(state_, spec, key, response, version_digest);
        if (authored_links_changed) {
            if (event->authored_links_revision->empty()) state_.control_erase(link_scope, key);
            else state_.control_set(link_scope, key, *event->authored_links_revision);
        }
        if (commit) commit();
    };
    // Structured rows keep their source ID when the provider corrects the record URL.
    const bool record_url_changed = known && (ex.method == "api" || ex.method == "records" ||
                                               ex.method == "html_messages") && known->url != url;
    const bool same_digest = known && known->content_sha256 == version_digest && !record_url_changed && !authored_links_changed &&
        !(publisher_link_refresh && !ex.links.empty());
    if (known && (same_digest || matches_youtube || matches_bluesky || matches_telegram ||
                  matches_publisher)) {
        auto unchanged = [&] {
            state_.save_item(state_watch, key, known->item_id, state_url, etag, modified, version_digest, known->version, now, false, revisit);
            checkpoint();
        };
        if (commit || discord_summary || !site.document_config_sha256.empty()) state_.transaction(unchanged);
        else unchanged();
        std::lock_guard<std::mutex> g(run.mu);
        run.unchanged += 1;
        return false;
    }
    if (site.selection && !withdrawn && (!known || known->version == 0) &&
        !kept_by(*site.selection, ex.language, ex.title + "\n" + ex.body)) {
        // Remembered, so it is not read again at once, and judged afresh if it changes.
        state_.transaction([&] {
            state_.save_item(state_watch, key, identity, state_url, etag, modified, version_digest, 0, now, true, revisit);
            checkpoint();
        });
        run.count(site, "not_kept");
        return false;
    }
    std::unique_lock<std::mutex> copies_lock(run.copies_mu, std::defer_lock);
    std::optional<CopyMatch> copy;
    std::optional<MainCopy> main_copy;
    std::string canonical_key;
    auto duplicates = json::Value::object();
    static const std::set<std::string> pages{"selectors", "generic", "pdf", "document_worker", "publisher_html", "publisher_rendered_html", "publisher_pdf"};
    if (spec.duplicates && !spec.duplicates->copies.empty() && !withdrawn && pages.count(ex.method) && !ex.body.empty()) {
        copies_lock.lock();
        if (!run.copies) run.copies.emplace(state_, spec.watch_id, *spec.duplicates);
        // A page built by its scripts sends the same bytes for every article.
        const bool own_bytes = !event || !event->provider.has("render");
        main_copy = MainCopy{key, identity, url, own_bytes ? raw.sha256 : "", text_print(ex.title, ex.body, ex.language, *spec.duplicates)};
        copy = run.copies->match(key, main_copy->source_sha256, main_copy->print);
        if (spec.duplicates->canonical_link && !ex.page_address.empty() && url_host(ex.page_address) == url_host(url)) {
            canonical_key = page_item_key(spec, site, ex.page_address);
            if (!copy) copy = run.copies->same_address(key, canonical_key);
        }
        if (copy) {
            auto main = json::Value::object();
            main.set("item_id", copy->main.item_id);
            main.set("url", copy->main.url);
            duplicates.set("role", "copy");
            duplicates.set("main", std::move(main));
            duplicates.set("reason", copy->reason);
            duplicates.set("hamming_distance", copy->distance);
            run.count(site, "copies_found");
        } else if (auto others = CopyIndex::copies_of(state_, spec.watch_id, key); others.size()) {
            duplicates.set("role", "main");
            duplicates.set("copies", std::move(others));
        }
    }
    if (copy && spec.duplicates->copies == "hold" && (!known || known->version == 0)) {
        state_.transaction([&] {
            state_.save_item(state_watch, key, identity, state_url, etag, modified, version_digest, 0, now, true, revisit);
            run.copies->note_copy(copy->main.key, url, copy->reason);
            checkpoint();
        });
        run.count(site, "copies_held");
        std::lock_guard<std::mutex> g(run.mu);
        name_copy(run, *copy, url);
        return false;
    }
    if (reserve_delivery && !reserve_delivery()) return false;
    int version = known ? known->version + 1 : 1;
    const auto [robots, robots_reason] = robots_record(site, got);
    json::Value item = json::Value::object();
    item.set("schema", item_schema());
    item.set("record_source", spec.record_source);
    item.set("item_id", identity);
    item.set("version", version);
    item.set("url", url);
    item.set("title", ex.title);
    item.set("text", ex.body);
    item.set("language", bcp47(ex.language));
    item.set("published_at", published_at);
    if (spec.record_source != "discord" && !ex.author.empty()) {
        json::Value a = json::Value::object();
        a.set("name", ex.author);
        item.set("author", a);
    }
    if (event && !event->author.is_null()) item.set("author", event->author);
    if (event && !event->thread.is_null()) item.set("thread", event->thread);
    json::Value community = json::Value::object();
    community.set("id", site.site_id);
    community.set("kind", spec.record_source == "discord" ? "channel" : "outlet");
    if (event && !event->community.is_null()) community = event->community;
    item.set("community", community);
    if (event && !event->media.is_null()) item.set("media", event->media);
    if (event && !event->engagement.is_null()) {
        auto engagement = event->engagement;
        if (!engagement.has("captured_at")) engagement.set("captured_at", utc_iso(fetched_at));
        item.set("engagement", std::move(engagement));
    }
    if (event && !event->reach.is_null()) {
        auto reach = event->reach;
        if (!reach.has("captured_at")) reach.set("captured_at", utc_iso(fetched_at));
        item.set("reach", std::move(reach));
    }
    if (event && !event->place.is_null()) item.set("place", event->place);
    if (event && !event->collected_via.empty()) item.set("collected_via", event->collected_via);
    const bool declared = got.declared_ua || (got.gate.decision && got.gate.decision->ua == "declared");
    std::string impersonation = declared ? "none" : transport_.impersonation(spec.impersonation_profile);
    std::string ua = declared ? declared_user_agent() : !site.user_agent.empty() ? site.user_agent :
                     impersonation == "none" ? browser_user_agent() : "impersonate:" + impersonation;
    item.set("provenance", provenance(spec, site, &got, ua, robots, got.gate.decision ? got.gate.decision->id : "", fetched_at));
    auto provider = http_record(response, charset, raw.sha256, index);
    if (event && event->provider.is_object())
        for (const auto& [name, value] : event->provider.members()) provider.set(name, value);
    if (ex.reading.is_object()) provider.set("reading", ex.reading);
    if (ex.language_check.is_object() && !withdrawn && spec.record_source != "ptt") provider.set("language_check", ex.language_check);
    if (duplicates.size()) provider.set("duplicates", std::move(duplicates));
    auto pictures = json::Value::array();
    for (const auto& position : ex.media) if (position.about.is_object()) pictures.push(position.about);
    // An address the admission withholds is not repeated here.
    const bool withheld = refs.size() && std::any_of(refs.as_array().begin(), refs.as_array().end(),
                                                    [](const auto& ref) { return starts_with(ref.str("outcome"), "withheld_"); });
    if (pictures.size() && !withheld) provider.set("pictures", std::move(pictures));
    if (pictures_read.size()) provider.set("pictures_read", std::move(pictures_read));
    if (!site.read_linked.empty())
        if (auto from = state_.control_get("linked_from:" + spec.watch_id, key)) provider.set("linked_from", *from);
    if (auto found = found_by(run, site, key); !found.is_null()) {
        found.erase("hop");
        found.erase("tries");
        provider.set("found_by", std::move(found));
    }
    if (std::any_of(site.seeds.begin(), site.seeds.end(), [](const Seed& seed) { return seed.kind == "json"; }))
        if (auto relations = state_.control_get("api_relations:" + spec.watch_id, key)) provider.set("api_relations", json::parse(*relations));
    item.set("provider_record", std::move(provider));
    json::Value w = json::Value::object();
    w.set("watch_id", spec.watch_id);
    w.set("spec_sha256", spec.digest);
    w.set("site_id", site.site_id);
    w.set("item_kind", event && !event->item_kind.empty() ? event->item_kind : site.item_kind);
    w.set("run_id", run.run_id);
    w.set("change", withdrawn ? "withdrawn" : (version > 1 ? "changed" : "new"));
    w.set("final_url", response.final_url);
    w.set("http_status", response.status);
    w.set("content_type", response.content_type());
    w.set("content_sha256", digest);
    w.set("body_sha256", raw.sha256);
    w.set("extraction", ex.method);
    w.set("language_source", ex.language_source);
    w.set("published_raw", ex.published ? ex.published->raw : "");
    w.set("published_precision", ex.published ? ex.published->precision : "none");
    w.set("link_text", link_text);
    w.set("links", links);
    w.set("egress", site.via_tor ? "tor" : run.egress);
    w.set("robots_reason", robots_reason);
    w.set("content_signal", got.robots ? got.robots->rules.content_signal() : "");
    w.set("impersonation", impersonation);
    item.set("watch", w);
    if (refs.size()) item.set("media_refs", std::move(refs));
    if (grounding) {
        auto origin = json::Value::object();
        origin.set("from_site", grounding->site_id);
        origin.set("query", grounding->query);
        origin.set("citation_url", grounding->citation_url);
        origin.set("provider", grounding->provider);
        item.set("grounding", std::move(origin));
    }
    if (dates.size()) item.set("event", std::move(dates));
    if (!site.read_linked.empty() && !withdrawn) queue_linked(run, site, key, url, ex.links);
    if (site.references && site.references->cited_by && version == 1 && !withdrawn) want_citing(run, site, key, url, ex.title);
    state_.transaction([&] {
        if (options_.stage_items) {
            if (withdrawn) options_.stage_items(item, {}, RawBody{});
            else options_.stage_items(item, {}, raw);
        }
        if (captured) state_.control_set("media_observation", identity, digest);
        if (copy) {
            run.copies->erase(key);
            run.copies->note_copy(copy->main.key, url, copy->reason);
        } else if (main_copy) {
            run.copies->put(std::move(*main_copy));
            if (!canonical_key.empty() && canonical_key != key) run.copies->names_address(key, canonical_key);
        }
        state_.save_item(state_watch, key, identity, state_url, etag, modified, version_digest, version, now, true, revisit);
        checkpoint();
    });
    std::lock_guard<std::mutex> g(run.mu);
    if (copy) name_copy(run, *copy, url);
    run.items.push_back(std::move(item));
    if (!options_.stage_items && (!event || ex.method == "document_worker")) run.raw.push_back(raw);
    run.sites[site.site_id][version == 1 ? "new" : "changed"] += 1;
    return true;
}

void Runner::emit_first_alert(Run& run, const Site& site) {
    const auto& plan = *site.first_alert;
    const auto& spec = run.spec;
    const auto& endpoint = site.seeds.front().url;
    if (options_.article_delivery_room && options_.article_delivery_room() <= 0) {
        run.count(site, "first_alert_delivery_deferred");
        return;
    }
    if (plan.pageviews) {
        emit_pageviews(run, site);
        return;
    }
    if (plan.wikimedia_edits) {
        emit_wikimedia_edits(run, site);
        return;
    }
    if (plan.maritime) {
        emit_maritime(run, site);
        return;
    }
    if (plan.movement) {
        emit_aircraft(run, site);
        return;
    }
    const bool paged = plan.provider == "cloudflare";
    Seed authenticated;
    authenticated.url = endpoint;
    std::optional<ApiCredential> credential;
    if (paged) {
        ApiRecipe auth;
        auth.credential_env = plan.credential_env;
        auth.credential_header = "Authorization";
        auth.credential_prefix = "Bearer ";
        authenticated.api = auth;
        credential = api_credential(auth);
        if (!credential) { run.refuse(endpoint, "api_credential_unavailable"); return; }
    }
    struct Page {
        Got got;
        std::vector<EventRecord> events;
        RawBody raw;
    };
    std::vector<Page> collected;
    const auto now = pacer_.now();
    const auto stop = [&] { return options_.cancelled && options_.cancelled(); };
    bool complete = false;
    for (int page = 0; page < (paged ? plan.max_pages : 1) && !stop(); ++page) {
        const auto url = first_alert_url(plan, endpoint, now, page);
        Got got;
        if (paged) {
            const auto host = public_http_host(url);
            if (!site.allows(host)) { run.refuse(endpoint, "first_alert_out_of_scope"); return; }
            got.gate = decisions_.gate(spec.record_source, host, site.terms_decision);
            if (!got.gate.ok || !got.gate.api_terms) {
                run.refuse(endpoint, got.gate.ok ? "api_terms_required" : got.gate.code);
                return;
            }
            got.ok = paced(run, site, url, credential->headers, got.response, false, got.gate, true, nullptr, nullptr, 0, &authenticated);
        } else got = get(run, site, url, {});
        if (!got.ok || stop()) return;
        auto& response = got.response;
        if (response.status != 200 || response.truncated || (credential && response.body.find(credential->secret) != std::string::npos)) {
            run.refuse(endpoint, "first_alert_page_unavailable", "provider poll did not return a complete usable page");
            return;
        }
        try {
            auto decoded = first_alert_page(plan, response.body, response.final_url);
            for (auto& event : decoded.events) event.fetched_at = pacer_.now();
            RawBody raw{sha256_hex(response.body), response.content_type(), "", spec.record_source};
            std::string{}.swap(response.body);
            collected.push_back({std::move(got), std::move(decoded.events), std::move(raw)});
            run.count(site, "first_alert_pages");
            if (!paged || decoded.rows < static_cast<size_t>(plan.page_size)) { complete = true; break; }
        } catch (const std::exception&) {
            run.refuse(endpoint, "first_alert_payload_unreadable", "provider poll did not match the First Alert event contract");
            return;
        }
    }
    if (!complete) {
        if (!stop()) run.refuse(endpoint, "first_alert_incomplete_coverage", "provider pagination reached its bound");
        return;
    }
    std::set<std::string> new_items;
    for (auto& page : collected) {
        std::erase_if(page.events, [&](const EventRecord& event) { return !first_alert_selected(plan, event); });
        for (const auto& event : page.events)
            if (!state_.item(spec.watch_id, event.item_id)) new_items.insert(event.item_id);
    }
    if (state_.item_count(spec.watch_id) + static_cast<long long>(new_items.size()) > plan.max_history) {
        run.refuse(endpoint, "first_alert_history_bound", "event history would exceed the configured bound");
        return;
    }
    for (auto& page : collected) for (auto& event : page.events) {
        if (stop()) return;
        auto known = state_.item(spec.watch_id, event.item_id);
        Extracted data{event.title, event.published, "", std::move(event.body), event.language, "declared",
                       std::move(event.links), {}, "first_alert_http"};
        emit_extracted(run, site, event.item_id, known, false, event.url, "", page.got, std::move(data), page.raw, "", &event);
    }
}

void Runner::emit_aircraft(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& spec = run.spec;
    const auto& endpoint = site.seeds.front().url;
    const auto stop = [&] { return options_.cancelled && options_.cancelled(); };
    auto got = get(run, site, endpoint, {{"Accept", "application/json"}});
    if (!got.ok || stop()) return;
    if (got.response.status != 200 || got.response.truncated) {
        run.refuse(endpoint, "first_alert_page_unavailable", "aircraft poll did not return a complete snapshot");
        return;
    }
    const auto now = pacer_.now();
    const RawBody digest{sha256_hex(got.response.body), got.response.content_type(), "", spec.record_source};
    auto publish = [&](const std::vector<MovementAlert>& alerts) {
        std::string{}.swap(got.response.body);
        return publish_movement(run, site, got, digest, now, alerts);
    };
    MovementMemory local;
    auto& movement = options_.movement ? *options_.movement : local;
    // The mode is part of the key even if a caller uses a standing watch ID that resembles a mission.
    const auto key = options_.page_namespace.empty() ? "standing:" + spec.watch_id : "mission:" + options_.page_namespace;
    try {
        movement.aircraft(key, spec.digest, *recipe.movement, got.response.body, now, publish);
    } catch (const std::invalid_argument&) {
        run.refuse(endpoint, "movement_snapshot_refused", "aircraft snapshot or its resulting region membership exceeded the route contract");
    }
}

bool Runner::publish_movement(Run& run, const Site& site, const Got& got, const RawBody& digest,
                              double observed, const std::vector<MovementAlert>& alerts) {
    const auto& recipe = *site.first_alert;
    const auto& watch = run.spec.watch_id;
    const auto stop = [&] { return options_.cancelled && options_.cancelled(); };
    std::vector<std::pair<EventRecord, std::optional<SeenItem>>> selected;
    long long new_items = 0;
    for (const auto& alert : alerts) {
        auto event = first_alert_movement_event(recipe, alert);
        if (!first_alert_selected(recipe, event)) continue;
        event.fetched_at = observed;
        auto known = state_.item(watch, event.item_id);
        if (!known) ++new_items;
        selected.emplace_back(std::move(event), std::move(known));
    }
    if (state_.item_count(watch) + new_items > recipe.max_history) {
        run.refuse(site.seeds.front().url, "first_alert_history_bound", "event history would exceed the configured bound");
        return false;
    }
    for (auto& [event, known] : selected) {
        if (stop()) return false;
        Extracted data{event.title, event.published, "", std::move(event.body), event.language, "declared",
                       std::move(event.links), {}, "first_alert_http"};
        emit_extracted(run, site, event.item_id, known, false, event.url, "", got, std::move(data), digest, "", &event);
    }
    return !stop();
}

void Runner::emit_maritime(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& stream = *recipe.maritime;
    const auto& spec = run.spec;
    const auto& endpoint = site.seeds.front().url;
    const auto host = public_http_host(endpoint);
    Got got;
    got.gate = decisions_.gate(spec.record_source, host, site.terms_decision);
    got.declared_ua = true;
    if (!got.gate.ok || !got.gate.api_terms) {
        run.refuse(endpoint, got.gate.ok ? "api_terms_required" : got.gate.code);
        return;
    }
    auto* worker = options_.worker;
    if (!options_.ais_worker || !worker || !worker->supports("aisstream_window")) {
        run.refuse(endpoint, "aisstream_worker_unavailable");
        return;
    }
    const auto stop = [&] { return options_.cancelled && options_.cancelled(); };
    auto args = json::Value::object();
    args.set("url", endpoint);
    args.set("terms_decision", got.gate.decision->id);
    args.set("stream_seconds", stream.stream_seconds);
    args.set("max_reports", stream.max_reports);
    args.set("timeout_seconds", spec.timeout_seconds);
    args.set("max_wire_bytes", spec.max_body_bytes);
    const auto result_limit = std::min<long long>(8 * 1024 * 1024, spec.max_body_bytes);
    args.set("max_result_bytes", result_limit);
    args.set("watchlist", json::Array(recipe.movement->watchlist.begin(), recipe.movement->watchlist.end()));
    auto regions = json::Value::array();
    for (const auto& region : recipe.movement->regions) {
        auto row = json::Value::object();
        row.set("name", region.name);
        row.set("country", region.country);
        row.set("south", region.south);
        row.set("west", region.west);
        row.set("north", region.north);
        row.set("east", region.east);
        regions.push(std::move(row));
    }
    args.set("regions", std::move(regions));
    auto pace = spec.pace;
    if (got.gate.decision->max_rate > 0) pace.min_delay = std::max(pace.min_delay, 1.0 / got.gate.decision->max_rate);
    pace.max_delay = std::max(pace.max_delay, pace.min_delay);
    bool granted = false, refused = false;
    std::optional<Pacer::Slot> slot;
    const auto permit = [&](const std::string& action) {
        if (action != "aisstream_connect" || granted || refused) {
            refused = true;
            return false;
        }
        try {
            slot.emplace(pacer_, host, pace, stop, [&] {
                if (options_.request_time && options_.request_time() <= stream.stream_seconds + 0.25)
                    throw HostUnavailable(host, "acquisition_stopped");
            });
        } catch (const HostUnavailable& why) {
            run.refuse(endpoint, why.reason());
            refused = true;
            return false;
        }
        granted = true;
        run.add(host, "requests");
        return true;
    };
    json::Value result;
    try {
        result = run.call_worker(*worker, "aisstream_window", std::move(args),
                                 spec.timeout_seconds + stream.stream_seconds + 1, stop, permit);
    } catch (const std::exception&) {
        run.refuse(endpoint, "aisstream_incomplete", "maritime worker did not finish its observation");
        return;
    }
    slot.reset();
    if (stop() || refused) return;
    const auto retry = result.integer("retry_after", 0);
    if (granted && result.str("outcome") == "deferred" && retry > 0 && retry <= 31 * 86400) {
        pacer_.throttled(host, pace, 0, std::to_string(retry));
        run.add(host, "throttled");
    }
    const auto* reports = result.find("reports");
    if (!granted || result.str("outcome") != "done" || !reports || !reports->is_array() ||
        reports->size() > static_cast<size_t>(stream.max_reports)) {
        run.refuse(endpoint, "aisstream_incomplete", "maritime worker did not return a complete bounded observation");
        return;
    }
    auto encoded = json::dump(*reports);
    if (encoded.size() > static_cast<size_t>(result_limit)) {
        run.refuse(endpoint, "aisstream_report_limit");
        return;
    }
    const auto now = pacer_.now();
    const RawBody digest{sha256_hex(encoded), "application/json", "", spec.record_source};
    std::string{}.swap(encoded);
    got.response.url = got.response.final_url = endpoint;
    got.response.status = 101;
    got.response.headers["content-type"] = "application/json";
    run.put(host, "last_status", 101);
    MovementMemory local;
    auto& movement = options_.movement ? *options_.movement : local;
    const auto key = options_.page_namespace.empty() ? "standing:" + spec.watch_id : "mission:" + options_.page_namespace;
    try {
        movement.maritime(key, spec.digest, *recipe.movement, reports->as_array(), now, [&](const auto& alerts) {
            return publish_movement(run, site, got, digest, now, alerts);
        });
    } catch (const std::invalid_argument&) {
        run.refuse(endpoint, "movement_snapshot_refused", "maritime reports or resulting region membership exceeded the route contract");
    }
}

void Runner::emit_wikimedia_edits(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& spec = run.spec;
    const auto& watch = spec.watch_id;
    const auto& endpoint = site.seeds.front().url;
    const auto stop = [&] { return options_.cancelled && options_.cancelled(); };
    WikimediaEditWindows windows(*recipe.wikimedia_edits);
    EventStreamBody stream({static_cast<double>(recipe.wikimedia_edits->stream_seconds), stop},
        [&](double started) { windows.begin(started); }, [&](const std::string& frame) { windows.observe(frame); });
    const auto got = get(run, site, endpoint, {{"Accept", "text/event-stream"}, {"Accept-Encoding", "identity"}},
                         false, nullptr, 0, &stream);
    if (!got.ok || stop()) return;
    if (got.response.status != 200 || got.response.truncated || !got.response.stream_complete) {
        run.refuse(endpoint, "wikimedia_edits_incomplete", "edit stream ended without a complete observation window");
        return;
    }
    auto alerts = windows.events(recipe);
    std::erase_if(alerts.events, [&](const auto& event) { return !first_alert_selected(recipe, event); });
    std::vector<std::optional<SeenItem>> known;
    for (const auto& event : alerts.events) known.push_back(state_.item(watch, event.item_id));
    if (state_.item_count(watch) + std::count(known.begin(), known.end(), std::nullopt) > recipe.max_history) {
        run.refuse(endpoint, "first_alert_history_bound", "event history would exceed the configured bound");
        return;
    }
    const RawBody digest{stream.digest(), got.response.content_type(), "", spec.record_source};
    for (size_t i = 0; i < alerts.events.size(); ++i) {
        if (stop()) return;
        auto& event = alerts.events[i];
        Extracted data{event.title, event.published, "", std::move(event.body), event.language, "declared",
                       std::move(event.links), {}, "first_alert_http"};
        emit_extracted(run, site, event.item_id, known[i], false, event.url, "", got, std::move(data), digest, "", &event);
    }
    run.count(site, "wikimedia_edit_streams");
}

void Runner::emit_pageviews(Run& run, const Site& site) {
    const auto& recipe = *site.first_alert;
    const auto& plan = *recipe.pageviews;
    const auto& watch = run.spec.watch_id;
    const auto& endpoint = site.seeds.front().url;
    const auto saved = state_.control_get("first_alert_pageviews", watch);
    const auto checkpoint = saved ? json::parse(*saved) : json::Value::object();
    auto hour = saved ? pageview_hour(checkpoint.str("next_hour")) : std::optional<long long>(plan.hourly_start);
    if (!hour) {
        run.refuse(endpoint, "pageviews_checkpoint_invalid");
        return;
    }
    if (checkpoint.has("publishing") && checkpoint.str("publishing") != run.spec.digest) {
        run.refuse(endpoint, "pageviews_revision_in_progress", "finish the current hour under its original recipe revision");
        return;
    }
    auto profile = json::Value::array();
    profile.push(endpoint);
    profile.push(plan.baseline_windows);
    for (const auto& [language, title] : plan.pages) profile.push(json::Value(json::Array{language, title}));
    const auto signature = sha256_hex(canonical_bytes(profile));
    json::Array baseline;
    if (checkpoint.str("profile") == signature) {
        const auto* history = checkpoint.find("counts");
        if (!history || !history->is_array() || history->size() > static_cast<size_t>(plan.baseline_windows) ||
            !std::all_of(history->as_array().begin(), history->as_array().end(), [&](const auto& row) {
                return row.is_array() && row.size() == plan.pages.size() &&
                    std::all_of(row.as_array().begin(), row.as_array().end(), [](const auto& count) {
                        return count.is_int() && count.as_int() >= 0;
                    });
            })) {
            run.refuse(endpoint, "pageviews_checkpoint_invalid");
            return;
        }
        baseline = history->as_array();
    }
    const auto stop = [&] { return options_.cancelled && options_.cancelled(); };
    PageviewBody reader(plan, stop);
    const int polls = options_.page_namespace.empty() ? 1 : plan.baseline_windows + 1 - static_cast<int>(baseline.size());
    for (int poll = 0; poll < polls && !stop(); ++poll) {
        if (static_cast<double>(*hour + 3600) > pacer_.now()) return;
        const auto url = pageview_dump_url(endpoint, *hour);
        const auto got = get(run, site, url, {{"Accept-Encoding", "identity"}}, false, nullptr, 0, &reader);
        if (!got.ok || stop()) return;
        auto digest = std::string{};
        try {
            if (got.response.status == 200 && !got.response.truncated) digest = reader.finish();
        } catch (const std::invalid_argument&) {
            // Invalid coverage leaves the checkpoint available for another poll.
        }
        if (digest.empty()) {
            run.refuse(url, "pageviews_incomplete", "expected a complete hourly gzip dump within the configured limits");
            return;
        }
        auto page = first_alert_pageview_events(recipe, *hour, reader.counts(), baseline);
        std::erase_if(page.events, [&](const auto& event) { return !first_alert_selected(recipe, event); });
        std::vector<std::optional<SeenItem>> known;
        for (const auto& event : page.events) known.push_back(state_.item(watch, event.item_id));
        if (state_.item_count(watch) + std::count(known.begin(), known.end(), std::nullopt) > recipe.max_history) {
            run.refuse(url, "first_alert_history_bound", "event history would exceed the configured bound");
            return;
        }
        const RawBody raw{std::move(digest), got.response.content_type(), "", run.spec.record_source};
        if (!page.events.empty()) {
            if (stop()) return;
            auto working = json::Value::object();
            working.set("next_hour", pageview_hour_iso(*hour));
            working.set("profile", signature);
            working.set("counts", json::Value(baseline));
            working.set("publishing", run.spec.digest);
            state_.control_set("first_alert_pageviews", watch, json::dump(working));
        }
        for (size_t i = 0; i < page.events.size(); ++i) {
            if (stop()) return;
            auto& event = page.events[i];
            Extracted data{event.title, event.published, "", std::move(event.body), event.language, "declared",
                           std::move(event.links), {}, "first_alert_http"};
            emit_extracted(run, site, event.item_id, known[i], false, event.url, "", got, std::move(data), raw, "", &event);
        }
        if (baseline.size() == static_cast<size_t>(plan.baseline_windows)) baseline.erase(baseline.begin());
        auto totals = json::Value::array();
        for (const auto count : reader.counts()) totals.push(count);
        baseline.push_back(std::move(totals));
        *hour += 3600;
        auto next = json::Value::object();
        next.set("next_hour", pageview_hour_iso(*hour));
        next.set("profile", signature);
        next.set("counts", json::Value(baseline));
        // Every selected alert and its version have been staged before moving the hour.
        state_.control_set("first_alert_pageviews", watch, json::dump(next));
        run.count(site, "pageview_hours");
    }
}

void Runner::emit_naver(Run& run, const Site& site) {
    const auto& recipe = *site.naver;
    const auto& watch = run.spec.watch_id;
    const auto scope = watch + ":" + recipe.kind;
    const auto seen_scope = "naver_seen:" + scope;
    const auto search_scope = "naver_search:" + scope;
    const auto start_scope = "naver_discovery:" + scope;
    const auto stopped = [&] { return options_.cancelled && options_.cancelled(); };
    const auto active = [&](const std::string& key) {
        if (state_.item(watch, "naver:" + key)) return false;
        const auto last = state_.control_get(seen_scope, key);
        return !last || std::stod(*last) <= pacer_.now();
    };
    const auto retire = [&](const std::string& key) {
        state_.control_set(seen_scope, key, std::to_string(naver_seen_until(pacer_.now(), recipe.seen_retention_days)));
        state_.finish_naver_lead(scope, key);
    };
    const auto fail = [&](const std::string& key) {
        state_.transaction([&] {
            if (state_.fail_naver_lead(scope, key, recipe.max_attempts)) {
                retire(key);
                run.count(site, "naver_abandoned");
            }
        });
    };
    int remaining = options_.article_delivery_room ? std::min(site.max_items_per_run, options_.article_delivery_room()) : site.max_items_per_run;
    if (remaining <= 0) { run.count(site, "naver_delivery_deferred"); return; }
    const auto reserve_article = [&] {
        if (!run.spec.naver_max_items) return true;
        std::lock_guard<std::mutex> lock(run.naver_budget_mu);
        if (run.naver_attempts < 0) {
            run.naver_attempts = 0;
            if (options_.resumable_run) {
                if (const auto saved = state_.control_get("naver_run", watch)) {
                    const auto checkpoint = json::parse(*saved);
                    if (checkpoint.str("run_id") == run.run_id) run.naver_attempts = static_cast<int>(checkpoint.integer("used"));
                }
            }
        }
        if (run.naver_attempts >= run.spec.naver_max_items) return false;
        ++run.naver_attempts;
        if (options_.resumable_run) {
            auto checkpoint = json::Value::object();
            checkpoint.set("run_id", run.run_id);
            checkpoint.set("used", run.naver_attempts);
            state_.control_set("naver_run", watch, json::dump(checkpoint));
        }
        return true;
    };

    std::vector<Seed> seeds;
    std::map<std::string, std::string> rss_owners;
    for (const auto& seed : site.seeds)
        if (recipe.rss_url.empty() || seed.kind != "naver_rss") seeds.push_back(seed);
    if (!recipe.rss_url.empty()) {
        state_.transaction([&] { state_.watch_naver_blogs(scope, recipe.rss_owners, recipe.max_watch_blogs, true); });
        for (const auto& owner : state_.due_naver_blogs(scope, pacer_.now(), recipe.rss_per_run)) {
            NaverLead lead;
            lead.owner = owner;
            Seed seed;
            seed.kind = "naver_rss";
            seed.url = naver_url(recipe.rss_url, lead);
            rss_owners.emplace(seed.url, owner);
            seeds.push_back(std::move(seed));
        }
    }

    const auto cursor = state_.control_get(start_scope, "next");
    auto start = std::find_if(seeds.begin(), seeds.end(), [&](const auto& seed) {
        return cursor && seed.url == *cursor;
    });
    size_t at = start == seeds.end() ? 0 : static_cast<size_t>(start - seeds.begin());
    int discovery_left = site.max_pages_per_run;
    int rss_left = recipe.rss_per_run;
    for (size_t visited = 0; visited < seeds.size() && !stopped(); ++visited) {
        const auto& seed = seeds[at];
        at = (at + 1) % seeds.size();
        const auto next_seed = seeds[at].url;
        const bool search = seed.kind == "naver_search";
        const auto rss = rss_owners.find(seed.url);
        const bool scheduled_rss = rss != rss_owners.end();
        auto& allowance = scheduled_rss ? rss_left : discovery_left;
        if (allowance <= 0) continue;
        const auto reschedule = [&](bool active_rss = true) {
            if (scheduled_rss) state_.poll_naver_blog(scope, rss->second, pacer_.now() + recipe.rss_refresh_seconds, active_rss);
        };
        const auto page_key = "naver:" + scope + " " + seed.url;
        const auto page = search ? std::nullopt : state_.page(page_key);
        std::string url = seed.url;
        int count = 0;
        if (search) {
            if (auto saved = state_.control_get(search_scope, seed.url); saved && !saved->empty()) {
                auto checkpoint = json::parse(*saved);
                url = checkpoint.str("url", seed.url);
                count = static_cast<int>(checkpoint.integer("pages"));
            }
        }
        std::set<std::string> visited_urls;
        const int page_limit = search ? recipe.search_pages : 1;
        for (; count < page_limit && allowance > 0 && !stopped() && visited_urls.insert(url).second; ++count) {
            --allowance;
            Headers headers;
            if (page && page->response_url == url) {
                if (!page->etag.empty()) headers.emplace_back("If-None-Match", page->etag);
                if (!page->last_modified.empty()) headers.emplace_back("If-Modified-Since", page->last_modified);
            }
            if (!site.allows(public_http_host(url))) {
                run.refuse(seed.url, "naver_next_out_of_scope");
                state_.control_set(search_scope, seed.url, "");
                break;
            }
            auto got = get(run, site, url, headers);
            if (!got.ok) {
                if (!stopped()) reschedule();
                break;
            }
            const auto& response = got.response;
            const bool direct = direct_response(response, url);
            if (response.status == 304) {
                if (headers.empty() || response.truncated || !direct)
                    run.refuse(url, "naver_discovery_unavailable", "HTTP 304 without a completed discovery page for the effective URL");
                else run.count(site, "naver_discovery_not_modified");
                if (!stopped()) reschedule();
                break;
            }
            if (response.status != 200 || response.truncated) {
                run.refuse(url, "naver_discovery_unavailable", response.truncated ? "response exceeded the byte limit" :
                           "HTTP " + std::to_string(response.status));
                if (search && (response.status == 404 || response.status == 410)) state_.control_set(search_scope, seed.url, "");
                reschedule(response.status != 404 && response.status != 410);
                break;
            }
            try {
                const auto body = seed.kind == "naver_rss" ? response.body : decode_body(response.body, response.header("content-type"), nullptr, site.extraction.default_encoding);
                const auto found = naver_discovery(recipe, seed, body);
                std::vector<std::pair<std::string, std::string>> fresh;
                std::set<std::string> new_blogs;
                for (const auto& lead : found.leads) {
                    auto key = lead.key(recipe);
                    if (active(key)) {
                        auto payload = lead.saved();
                        payload.set("queued_day", utc_day(pacer_.now()));
                        fresh.emplace_back(std::move(key), json::dump(payload));
                    }
                    if (search && !recipe.rss_url.empty()) new_blogs.insert(lead.owner);
                }
                const bool more = search && !fresh.empty() && !found.next.empty() && found.next != url &&
                    !visited_urls.count(found.next) && count + 1 < page_limit && site.allows(public_http_host(found.next));
                if (search && !found.next.empty() && !site.allows(public_http_host(found.next)))
                    run.refuse(seed.url, "naver_next_out_of_scope");
                bool saved = false;
                state_.transaction([&] {
                    saved = state_.queue_naver_leads(scope, fresh);
                    if (!saved) return;
                    state_.watch_naver_blogs(scope, {new_blogs.begin(), new_blogs.end()}, recipe.max_watch_blogs);
                    if (search) {
                        auto checkpoint = json::Value::object();
                        checkpoint.set("url", found.next);
                        checkpoint.set("pages", count + 1);
                        state_.control_set(search_scope, seed.url, more ? json::dump(checkpoint) : "");
                    } else {
                        state_.save_page(page_key, direct ? response.header("etag") : "",
                                         direct ? response.header("last-modified") : "",
                                         sha256_hex(response.body), pacer_.now(), response.final_url);
                        reschedule();
                    }
                });
                run.count(site, "naver_discovery_pages");
                if (!saved || !more) break;
                url = found.next;
            } catch (const std::exception& e) {
                run.refuse(seed.url, "naver_discovery_unreadable", e.what());
                reschedule();
                break;
            }
        }
        if (!stopped()) state_.control_set(start_scope, "next", next_seed);
    }

    struct Read {
        std::string key;
        NaverLead lead;
        Got got;
        std::string charset;
        NaverObservation observation;
    };
    std::vector<Read> batch;
    size_t batch_bytes = 0;
    auto deliver = [&] {
        auto reactions = json::Value::object();
        if (!batch.empty() && !recipe.reactions_url.empty() && !stopped()) {
            std::vector<std::string> ids;
            for (const auto& read : batch) ids.push_back(naver_reaction_id(recipe, read.lead));
            const auto got = get(run, site, naver_reaction_query(recipe, ids), {});
            if (got.ok && got.response.status == 200 && !got.response.truncated) {
                try { reactions = naver_reactions(got.response.body); }
                catch (const std::exception&) { run.count(site, "naver_reactions_failed"); }
            } else run.count(site, "naver_reactions_failed");
        }
        for (auto& read : batch) {
            auto& observation = read.observation;
            auto& event = observation.event;
            event.provider.set("lead_key", read.key);
            if (state_.control_get("naver_occurrence:" + watch, event.item_id)) {
                state_.transaction([&] { retire(read.key); });
                continue;
            }
            if (const auto* values = reactions.find(naver_reaction_id(recipe, read.lead))) {
                int64_t likes = 0;
                for (const auto& [key, value] : values->members())
                    if (value.is_int() && value.as_int() <= INT64_MAX - likes) likes += value.as_int();
                if (event.engagement.is_null()) event.engagement = json::Value::object();
                event.engagement.set("likes", likes);
                event.provider.set("reactions", *values);
            }
            const auto& response = read.got.response;
            RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
            const auto key = "naver:" + read.key;
            const auto linked = recipe.rss_url.empty() ? std::vector<std::string>{} : naver_linked_blogs(recipe, observation.content.links);
            if (emit_extracted(run, site, key, {}, false, naver_url(recipe.public_url, read.lead), read.lead.title,
                               read.got, std::move(observation.content), raw, read.charset, &event, nullptr, nullptr,
                               [&] {
                                   state_.control_set("naver_occurrence:" + watch, event.item_id, read.key);
                                   state_.finish_naver_lead(scope, read.key);
                                   state_.watch_naver_blogs(scope, linked, recipe.max_watch_blogs);
                                   if (recipe.comments && read.got.response.status == 200)
                                       schedule_naver_comments(run, site, event.item_id, read.lead, event.community);
                               })) {
                if (!options_.stage_items) {
                    std::lock_guard<std::mutex> guard(run.mu);
                    run.raw.push_back(std::move(raw));
                }
            }
        }
        if (!batch.empty() && options_.on_items && options_.stage_items) flush(run);
        batch.clear();
        batch_bytes = 0;
    };
    for (const auto& [key, payload] : state_.naver_leads(scope, remaining)) {
        if (stopped()) break;
        auto lead = naver_lead(json::parse(payload));
        if (!lead || !active(key)) { state_.finish_naver_lead(scope, key); continue; }
        if (!reserve_request_item(run.run_id, key) || !reserve_article()) break;
        if (recipe.kind == "cafe" && lead->club.empty()) {
            const auto club_key = ascii_lower(lead->owner);
            const auto cache = "naver_cafe:" + scope;
            lead->club = state_.control_get(cache, club_key).value_or("");
            if (lead->club.empty()) {
                auto home = get(run, site, naver_url(recipe.cafe_home_url, *lead), {});
                if (!home.ok) continue;
                if (home.response.status == 200 && !home.response.truncated) lead->club = naver_club_id(home.response.body);
                if (lead->club.empty()) { fail(key); continue; }
                state_.control_set(cache, club_key, lead->club);
            }
        }
        const auto url = naver_url(recipe.article_url, *lead);
        auto got = get(run, site, url, {});
        if (!got.ok) continue;
        const auto status = got.response.status;
        if (status == 404 || status == 410) { state_.transaction([&] { retire(key); }); continue; }
        if (got.response.truncated || (status != 200 && !(recipe.kind == "cafe" && status == 401))) { fail(key); continue; }
        try {
            std::string charset;
            const auto text = decode_body(got.response.body, got.response.header("content-type"), &charset, site.extraction.default_encoding);
            auto item = naver_observation(recipe, *lead, text, got.response.final_url, status);
            if (!item) { fail(key); continue; }
            auto known = state_.control_get("naver_occurrence:" + watch, item->event.item_id);
            if (known && *known != key) { state_.transaction([&] { retire(key); }); continue; }
            if (std::any_of(batch.begin(), batch.end(), [&](const auto& read) {
                return read.observation.event.item_id == item->event.item_id;
            })) continue;
            if (batch_bytes + got.response.body.size() > 8 * 1024 * 1024 && !batch.empty()) deliver();
            batch_bytes += got.response.body.size();
            batch.push_back({key, std::move(*lead), std::move(got), std::move(charset), std::move(*item)});
            if (batch.size() >= 20) deliver();
        } catch (const std::exception& e) {
            run.refuse(url, "naver_article_unreadable", e.what());
            fail(key);
        }
    }
    deliver();
    if (recipe.comments) emit_naver_comments(run, site);
}

void Runner::schedule_naver_comments(const Run& run, const Site& site, const std::string& article,
                                     const NaverLead& origin, const json::Value& community) {
    auto lead = origin;
    const auto& kind = site.naver->kind;
    if (kind == "cafe") lead.club = community.str("id");
    const auto now = pacer_.now();
    auto thread = json::Value::object();
    thread.set("lead", lead.saved());
    thread.set("community", community);
    thread.set("started_at", now);
    state_.queue_naver_thread(run.spec.watch_id + ":" + kind, article, now, json::dump(thread));
}

void Runner::emit_naver_comments(Run& run, const Site& site) {
    const auto& recipe = *site.naver;
    const auto& plan = *recipe.comments;
    const auto& watch = run.spec.watch_id;
    const auto scope = watch + ":" + recipe.kind;
    int pages_left = plan.pages_per_run;
    int items_left = std::min(plan.items_per_run, options_.article_delivery_room ? options_.article_delivery_room() : plan.items_per_run);
    const auto stopped = [&] { return options_.cancelled && options_.cancelled(); };
    if (plan.backfill_seconds && items_left > 0 && !stopped()) {
        const Regex lead_pattern(recipe.lead_pattern);
        for (const auto& [article, url] : state_.naver_comment_candidates(watch, recipe.kind,
             pacer_.now() - plan.backfill_seconds, plan.visits_per_run)) {
            const auto key = state_.control_get("naver_occurrence:" + watch, article);
            const auto parts = split(article, '/');
            const auto legacy = key ? split(*key, ':') : std::vector<std::string>{};
            if (parts.size() != 3 || parts[0] != recipe.kind) continue;
            NaverLead lead;
            lead.post = parts[2];
            lead.owner = parts[1];
            if (recipe.kind == "cafe") {
                lead.club = parts[1];
                if (legacy.size() != 2) continue;
                lead.owner = legacy[1].substr(0, legacy[1].find('/'));
            }
            if (const auto match = lead_pattern.search(url); match && match->named("post") == lead.post)
                lead.owner = match->named("owner").value_or(lead.owner);
            lead.route = recipe.kind == "news" ? "section" : recipe.kind == "cafe" ? "search" : "rss";
            if (!naver_lead(lead.saved())) continue;
            auto community = json::Value::object();
            community.set("id", parts[1]);
            community.set("kind", recipe.kind == "blog" ? "page" : recipe.kind == "cafe" ? "group" : "outlet");
            if (key) if (const auto ack = state_.control_get("naver_delivery:" + watch, "naver:" + *key)) {
                const auto record = json::parse(*ack);
                if (const auto* held = record.find("community")) community = *held;
            }
            schedule_naver_comments(run, site, article, lead, community);
        }
    }
    const auto due_threads = state_.due_naver_threads(scope, pacer_.now(), plan.visits_per_run);
    for (const auto& [due, article] : due_threads) {
        if (items_left <= 0 || stopped()) break;
        auto thread = json::parse(state_.naver_thread(scope, article));
        const auto lead = naver_lead(*thread.find("lead"));
        if (!lead) { run.count(site, "naver_comment_invalid_visit"); state_.finish_naver_thread(scope, article); continue; }
        if (thread.str("recipe") != run.spec.digest) {
            thread.erase("progress");
            thread.set("recipe", run.spec.digest);
        }
        if (!thread.has("progress")) {
            auto progress = json::Value::object();
            progress.set("top_cursor", plan.first);
            progress.set("parents", json::Value::array());
            progress.set("history", json::Value::array());
            progress.set("reply_history", json::Value::array());
            thread.set("progress", std::move(progress));
        }
        auto& progress = *thread.find("progress");
        auto save = [&](double next_due) { state_.save_naver_thread(scope, article, next_due, json::dump(thread)); };
        auto finish_visit = [&] {
            const auto revisit = static_cast<size_t>(thread.integer("revisit"));
            if (revisit >= plan.revisit_after_seconds.size()) state_.finish_naver_thread(scope, article);
            else {
                const auto next_due = std::max(pacer_.now() + 1, thread.find("started_at")->as_number() + plan.revisit_after_seconds[revisit]);
                thread.set("revisit", revisit + 1);
                thread.erase("progress");
                save(next_due);
            }
            run.count(site, "naver_comment_visits");
        };
        while (items_left > 0 && !stopped()) {
            const bool replying = progress.find("parents")->size() != 0;
            if (!replying && progress.has("top_done")) { finish_visit(); break; }
            const auto parent = replying ? progress.find("parents")->as_array().front().as_string() : "";
            const auto cursor = progress.str(replying ? "reply_cursor" : "top_cursor", plan.first);
            const auto url = naver_comment_url(plan, *lead, parent, cursor);
            auto* checkpoint = progress.find("page");
            Got got;
            double fetched_at = pacer_.now();
            if (checkpoint) {
                auto& response = got.response;
                response.url = url;
                response.final_url = checkpoint->str("final_url");
                const auto host = public_http_host(response.final_url);
                if (site.allows(host)) got.gate = decisions_.gate(run.spec.record_source, host, site.terms_decision);
                const bool was_overridden = checkpoint->find("overridden")->as_bool();
                if (!got.gate.ok || !got.gate.decision || got.gate.decision->id != checkpoint->str("decision") ||
                    (was_overridden && (!got.gate.robots_override || !options_.allow_robots_override))) {
                    progress.erase("page");
                    checkpoint = nullptr;
                    save(due);
                } else {
                    response.status = 200;
                    response.body = checkpoint->str("body");
                    response.headers["content-type"] = checkpoint->str("mime");
                    got.overridden = was_overridden;
                    fetched_at = checkpoint->find("fetched_at")->as_number();
                }
            }
            if (!checkpoint) {
                if (pages_left <= 0) break;
                --pages_left;
                got = get(run, site, url, {}, false, nullptr, plan.max_page_bytes);
                if (!got.ok) {
                    run.count(site, "naver_comment_deferred");
                    save(pacer_.now() + 60);
                    break;
                }
                const auto& response = got.response;
                if (response.status == 404 || response.status == 410) {
                    if (!replying) { finish_visit(); break; }
                    auto& parents = progress.find("parents")->as_array();
                    parents.erase(parents.begin());
                    progress.erase("reply_cursor");
                    progress.find("reply_history")->as_array().clear();
                    save(due);
                    continue;
                }
                if (response.status != 200 || response.truncated || utf8_sanitize(response.body) != response.body) {
                    run.refuse(url, "naver_comment_page_unavailable", "unexpected HTTP status, truncation, or encoding");
                    save(pacer_.now() + 60);
                    break;
                }
                fetched_at = pacer_.now();
                auto page = json::Value::object();
                page.set("body", response.body);
                page.set("final_url", response.final_url);
                page.set("mime", response.content_type());
                page.set("decision", got.gate.decision->id);
                page.set("overridden", got.overridden);
                page.set("fetched_at", fetched_at);
                page.set("row", 0);
                progress.set("page", std::move(page));
                checkpoint = progress.find("page");
                save(due);
            }
            NaverCommentPage page;
            try {
                page = naver_comment_page(got.response.body, recipe, *lead, article, parent, cursor, *thread.find("community"));
            } catch (const std::exception&) {
                progress.erase("page");
                run.refuse(url, "naver_comment_page_unreadable", "response does not match the configured comment fields");
                save(pacer_.now() + 60);
                break;
            }
            const auto& response = got.response;
            RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
            auto offset = static_cast<size_t>(checkpoint->integer("row"));
            const auto initial_room = items_left;
            for (; offset < page.items.size() && items_left > 0 && !stopped(); ++offset) {
                auto& item = page.items[offset];
                item.event.fetched_at = fetched_at;
                const auto key = "naver-comment:" + item.event.item_id;
                const auto known = state_.item(watch, key);
                if (emit_extracted(run, site, key, known, true, item.event.url, "", got, std::move(item.content), raw,
                                   "utf-8", &item.event)) --items_left;
            }
            if (initial_room != items_left) {
                if (options_.on_items && options_.stage_items) flush(run);
                if (!options_.stage_items) {
                    std::lock_guard<std::mutex> lock(run.mu);
                    run.raw.push_back(std::move(raw));
                }
            }
            if (offset < page.items.size()) {
                checkpoint->set("row", offset);
                save(due);
                run.count(site, "naver_comment_pending");
                break;
            }
            auto& history = progress.find(replying ? "reply_history" : "history")->as_array();
            history.emplace_back(sha256_hex(cursor));
            const auto next_digest = sha256_hex(page.next);
            if (history.size() >= 10000 || (!page.next.empty() && std::any_of(history.begin(), history.end(), [&](const auto& token) {
                    return token.as_string() == next_digest;
                }))) {
                run.refuse(url, "naver_comment_cursor_stalled", "repeated or overlong pagination");
                page.next.clear();
            }
            if (replying) {
                if (page.next.empty()) {
                    auto& parents = progress.find("parents")->as_array();
                    parents.erase(parents.begin());
                    progress.erase("reply_cursor");
                    progress.find("reply_history")->as_array().clear();
                } else progress.set("reply_cursor", page.next);
            } else {
                if (page.next.empty()) progress.set("top_done", true);
                else progress.set("top_cursor", page.next);
                for (const auto& id : page.parents) progress.find("parents")->as_array().emplace_back(id);
            }
            progress.erase("page");
            save(due);
            run.count(site, "naver_comment_pages");
        }
    }
}

void Runner::read_discord_pages(Run& run, const Site& site) {
    const auto& spec = run.spec;
    const auto scope = "discord_pagination:" + spec.watch_id + ":" + site.site_id;
    struct Page {
        std::string url, root_key;
        long long pass;
        bool new_pass;
    };
    std::deque<Page> pending;
    std::set<std::string> roots;
    for (const auto& seed : site.seeds) {
        const auto root = canonical_url(seed.url);
        if (!roots.insert(root).second) continue;
        const auto root_key = sha256_hex(root);
        const auto previous = state_.control_get(scope, root_key);
        const auto saved = previous ? json::parse(*previous) : json::Value::object();
        const auto resume = saved.str("next");
        const bool continuing = saved.str("revision") == spec.digest && site.allows_discord_public_url(resume);
        pending.push_back({continuing ? resume : root, root_key, saved.integer("pass") + (continuing ? 0 : 1),
                           !continuing});
    }
    if (const auto turn = state_.control_get(scope, "next_root")) {
        auto first = std::find_if(pending.begin(), pending.end(), [&](const auto& page) { return page.root_key == *turn; });
        if (first != pending.end()) std::rotate(pending.begin(), first, pending.end());
    }

    int pages = 0, emitted = 0;
    while (!pending.empty() && pages < site.max_pages_per_run && emitted < site.max_items_per_run &&
           !(options_.cancelled && options_.cancelled())) {
        auto page = std::move(pending.front());
        pending.pop_front();
        ++pages;
        run.count(site, "message_pages_attempted");
        const auto key = item_key(site, page.url);
        const auto known = state_.item(spec.watch_id, key);
        const bool cached = known && starts_with(known->content_sha256, discord_page_revision(spec));
        Headers headers;
        if (cached && discord_has_validator(state_, spec, key, page.url, *known)) {
            if (!known->etag.empty()) headers.emplace_back("If-None-Match", known->etag);
            if (!known->last_modified.empty()) headers.emplace_back("If-Modified-Since", known->last_modified);
        }
        auto got = get(run, site, page.url, headers);
        if (!got.ok) continue;
        const auto& response = got.response;
        const auto cache = discord_page_links(spec);
        std::optional<std::string> next;
        if (response.status == 304 && !headers.empty() && direct_response(response, page.url)) {
            next = state_.control_get(cache, key);
            run.count(site, "message_page_not_modified");
        } else if (response.status == 404 || response.status == 410) {
            run.refuse(page.url, "discord_page_unavailable", "HTTP " + std::to_string(response.status));
            next = "";  // Next sweep starts at the admitted seed.
        } else if (response.status == 200 && !response.truncated) {
            try { next = emit_discord_messages(run, site, key, known, false, page.url, got, emitted); }
            catch (const std::exception& e) { run.refuse(page.url, "extraction_failed", e.what()); }
            if (!next) {
                pending.push_back(std::move(page));
                break;  // A partially processed page remains first in this chain.
            }
        } else {
            run.refuse(page.url, "discord_page_unavailable",
                       response.truncated ? "page exceeded the response limit" : "HTTP " + std::to_string(response.status));
        }
        if (!next) continue;
        if (!next->empty() && !site.allows_discord_public_url(*next)) next->clear();

        const auto visited = scope + ":visited:" + page.root_key;
        const auto pass = std::to_string(page.pass);
        bool cycle = false;
        state_.transaction([&] {
            if (!next->empty()) {
                if (page.new_pass) state_.control_clear(visited);
                state_.control_set(visited, sha256_hex(page.url), pass);
                const auto final_url = canonical_url(response.final_url);
                if (final_url != page.url) state_.control_set(visited, sha256_hex(final_url), pass);
                cycle = state_.control_get(visited, sha256_hex(*next)) == pass;
                if (cycle) next->clear();
            }
            if (next->empty()) state_.control_clear(visited);
            auto saved = json::Value::object();
            saved.set("revision", spec.digest);
            saved.set("pass", page.pass);
            saved.set("next", *next);
            state_.control_set(scope, page.root_key, json::dump(saved));
        });
        if (cycle) run.refuse(page.url, "discord_pagination_cycle");
        if (!next->empty()) {
            page.url = std::move(*next);
            page.new_pass = false;
            pending.push_back(std::move(page));
        }
    }
    state_.control_set(scope, "next_root", pending.empty() ? "" : pending.front().root_key);
}

std::optional<std::string> Runner::emit_discord_messages(Run& run, const Site& site, const std::string& key,
                                                         const std::optional<SeenItem>& known, bool revisit,
                                                         const std::string& url, const Got& got, int& emitted) {
    const auto& spec = run.spec;
    const auto& response = got.response;
    const auto& mapping = *site.discord_messages;
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
    const auto fingerprint = discord_page_revision(spec) + sha256_hex(response.final_url + "\n" + raw.sha256);
    const auto page_id = known ? known->item_id : item_identity(spec, key);
    const auto page_version = known ? known->version : 1;
    const bool unchanged = known && known->content_sha256 == fingerprint;
    auto save_page = [&](bool complete) {
        const bool retain_validators = complete && direct_response(response, url);
        state_.save_item(spec.watch_id, key, page_id, url, retain_validators ? response.header("etag") : "",
                         retain_validators ? response.header("last-modified") : "", complete ? fingerprint : "",
                         page_version, pacer_.now(), complete && !unchanged, complete && revisit);
        if (complete) save_discord_validator(state_, spec, key, response, fingerprint);
    };
    if (unchanged) {
        state_.transaction([&] { save_page(true); });
        run.count(site, "message_page_unchanged");
        return state_.control_get(discord_page_links(spec), key).value_or("");
    }
    // A partial traversal needs the full page again. Clear validators before staging any rows.
    save_page(false);
    std::string charset;
    decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
    auto read = pages_->messages(spec, site, response.body, response.header("content-type"), response.final_url);
    std::set<std::string> following;
    if (!mapping.next.empty()) {
        for (const auto& href : read.next) {
            if (href.empty()) continue;
            auto target = canonical_url(url_join(response.final_url, href));
            const auto access = site.discord_page_access(target);
            if (access == DiscordPageAccess::out_of_scope) {
                run.refuse(url, "discord_next_page_out_of_scope");
            } else if (access == DiscordPageAccess::allowed) {
                following.insert(std::move(target));
            }
        }
    }
    if (following.size() > 1) run.refuse(url, "discord_pagination_ambiguous");
    const auto next = following.size() == 1 ? *following.begin() : "";
    auto messages = std::move(read.rows);
    if (read.unreadable) run.count(site, "message_rows_unreadable", read.unreadable);
    if (messages.empty()) {
        run.refuse(url, "discord_message_rows_missing", "no readable message rows");
        if (mapping.next.empty()) return std::nullopt;
    }
    std::map<std::string, int> counts;
    for (const auto& message : messages) ++counts[message.id];
    const auto cursor_scope = "discord_message_cursor:" + spec.watch_id;
    if (const auto previous = state_.control_get(cursor_scope, key); previous && !previous->empty()) {
        auto position = std::find_if(messages.begin(), messages.end(),
                                     [&](const auto& message) { return message.id == *previous; });
        if (position != messages.end()) std::rotate(messages.begin(), std::next(position), messages.end());
    }
    const auto emitted_before = emitted;
    bool complete = true;
    std::string last_processed;
    for (auto& message : messages) {
        if (counts[message.id] > 1) { run.count(site, "message_id_ambiguous"); continue; }
        const auto message_key = site.site_id + ":discord-message:" + message.id;
        if ((options_.cancelled && options_.cancelled()) || emitted >= site.max_items_per_run ||
            !reserve_request_item(run.run_id, message_key)) {
            run.count(site, "deferred");
            complete = false;
            break;
        }
        auto prior = state_.item(spec.watch_id, message_key);
        const auto& permalink = site.allows_discord_public_url(message.permalink) ? message.permalink :
            prior && site.allows_discord_public_url(prior->url) ? prior->url : response.final_url;
        EventRecord evidence;
        evidence.provider = json::Value::object();
        evidence.provider.set("public_message_id", message.id);
        if (!mapping.reply.empty()) {
            evidence.thread = json::Value::object();
            evidence.thread.set("post_id", prior ? prior->item_id : item_identity(spec, message_key));
            if (!message.reply_id.empty() && site.allows_discord_public_url(message.reply_url) &&
                url_host(message.reply_url) == url_host(response.final_url) && got.robots &&
                got.robots->rules.allowed(message.reply_url)) {
                const auto parent_key = site.site_id + ":discord-message:" + message.reply_id;
                evidence.thread.set("parent_id", item_identity(spec, parent_key));
                evidence.thread.set("post_kind", "reply");
                auto reply = json::Value::object();
                reply.set("public_message_id", message.reply_id);
                reply.set("url", message.reply_url);
                evidence.provider.set("public_reply", std::move(reply));
                evidence.revision = message.reply_url;
            }
        }
        if (emit_extracted(run, site, message_key, prior, false, permalink, "", got, std::move(message.content),
                           raw, charset, &evidence)) {
            ++emitted;
            if (options_.on_items && options_.stage_items && emitted % 2000 == 0) flush(run);
        }
        last_processed = message.id;
    }
    if (emitted > emitted_before && !options_.stage_items) {
        std::lock_guard<std::mutex> g(run.mu);
        run.raw.push_back(std::move(raw));
    }
    if (complete) {
        state_.transaction([&] {
            save_page(true);
            state_.control_set(cursor_scope, key, "");
            if (!mapping.next.empty()) state_.control_set(discord_page_links(spec), key, next);
        });
    } else if (!last_processed.empty()) {
        state_.control_set(cursor_scope, key, last_processed);
    }
    if (!complete) return std::nullopt;
    return next;
}

void Runner::emit_ranked_chart(Run& run, const Site& site, const Seed& seed) {
    const auto& mapping = *seed.ranked_chart;
    const auto& zone = site.extraction.timezone;
    auto local_day = [&](double t) { return utc_iso(t + zone_offset(zone, t)).substr(0, 10); };
    const auto request_day = local_day(pacer_.now());
    const auto page_scope = "ranked_html:" + run.spec.watch_id + ":" + run.spec.digest + ":" + site.site_id + ":";
    const auto snapshot_scope = "ranked_html_snapshot";
    const auto request_key = page_scope + request_day;
    const auto held = state_.page(request_key);
    const auto saved = json::parse(state_.control_get(snapshot_scope, request_key).value_or("{}"));
    const auto saved_date = saved.str("chart_date");
    const auto saved_version = saved.integer("item_version");
    auto same_chart_version = [&] {
        if (saved_date.empty() || saved_version <= 0 || saved.str("snapshot_sha256").empty()) return false;
        const auto item = state_.item(run.spec.watch_id, site.site_id + ":" + saved_date);
        return item && item->version == saved_version && item->item_id == saved.str("item_id") &&
            item->content_sha256 == saved.str("item_sha256");
    };
    Headers headers;
    if (held && held->response_url == seed.url && saved.str("body_sha256") == held->body_sha256 &&
        same_chart_version()) {
        if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
        if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
    }
    auto got = get(run, site, seed.url, headers, false, nullptr, 0, nullptr, [](const auto&) { return false; });
    if (!got.ok || (options_.cancelled && options_.cancelled())) return;
    const auto& response = got.response;
    const auto observed = pacer_.now();
    const auto day = local_day(observed);
    auto observation = json::Value::object();
    observation.set("observed_at", utc_iso(observed));
    observation.set("observation_date", day);
    observation.set("http_status", response.status);
    auto record_observation = [&](const std::string& body_digest) {
        observation.set("body_sha256", body_digest);
        std::lock_guard<std::mutex> lock(run.mu);
        run.ranked_charts.set(site.site_id, std::move(observation));
    };
    if (response.status == 304 && !response.truncated && held && !headers.empty() &&
        day == request_day && direct_response(response, seed.url)) {
        bool refreshed = false;
        state_.transaction([&] {
            if (!same_chart_version()) return;
            const auto etag = response.header("etag");
            const auto modified = response.header("last-modified");
            state_.save_page(request_key, etag.empty() ? held->etag : etag,
                             modified.empty() ? held->last_modified : modified, held->body_sha256, observed, seed.url);
            refreshed = true;
        });
        if (refreshed) {
            observation.set("chart_date", saved_date);
            observation.set("snapshot_sha256", saved.str("snapshot_sha256"));
            record_observation(held->body_sha256);
            run.count(site, "ranked_charts_not_modified");
            return;
        }
    }
    const auto mime = response.content_type();
    if (response.status != 200 || response.truncated || !direct_response(response, seed.url) ||
        (mime != "text/html" && mime != "application/xhtml+xml")) {
        run.refuse(seed.url, "ranked_chart_unavailable", "expected a complete HTTP 200 HTML page");
        return;
    }
    RawBody raw{sha256_hex(response.body), mime, response.body, run.spec.record_source};
    std::string charset;
    RankedChart chart;
    try {
        decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset, site.extraction.default_encoding);
        chart = pages_->chart(run.spec, site, response.body, response.header("content-type"), response.final_url, day);
    } catch (const std::exception& error) {
        run.refuse(seed.url, "ranked_chart_unreadable", error.what());
        return;
    }
    if (options_.cancelled && options_.cancelled()) return;

    const auto key = site.site_id + ":" + chart.day;
    auto evidence = json::Value::object();
    evidence.set("schema", "ghimera.ranked-chart/1");
    evidence.set("kind", mapping.kind);
    evidence.set("chart_id", site.site_id);
    evidence.set("chart_name", mapping.name);
    evidence.set("chart_date", chart.day);
    evidence.set("chart_timezone", zone);
    evidence.set("date_basis", mapping.date.empty() ? "observed" : "provider");
    evidence.set("rows", std::move(chart.rows));
    EventRecord event;
    event.item_kind = "ranked_chart";
    event.revision = sha256_hex(canonical_bytes(evidence));
    observation.set("chart_date", chart.day);
    observation.set("snapshot_sha256", event.revision);
    evidence.set("snapshot_sha256", event.revision);
    evidence.set("observed_at", utc_iso(observed));
    event.fetched_at = observed;
    event.provider = json::Value::object();
    event.provider.set("ranking", std::move(evidence));
    const auto& lang = site.extraction.language;
    Extracted content{mapping.name, {}, {}, std::move(chart.text), lang.empty() ? "und" : lang,
                      lang.empty() ? "ranked_html" : "declared", std::move(chart.links), {}, "ranked_html"};
    auto checkpoint = [&] {
        const auto page_key = page_scope + day;
        // The recipe-specific HTTP cache can survive a change to the shared item.
        const auto item = state_.item(run.spec.watch_id, key);
        if (!item) throw std::logic_error("ranked chart checkpoint requires a saved item");
        auto snapshot = json::Value::object();
        snapshot.set("chart_date", chart.day);
        snapshot.set("snapshot_sha256", event.revision);
        snapshot.set("body_sha256", raw.sha256);
        snapshot.set("item_id", item->item_id);
        snapshot.set("item_version", item->version);
        snapshot.set("item_sha256", item->content_sha256);
        state_.save_page(page_key, response.header("etag"), response.header("last-modified"),
                         raw.sha256, observed, seed.url);
        state_.control_set(snapshot_scope, page_key, json::dump(snapshot));
    };
    const auto prior = state_.item(run.spec.watch_id, key);
    const bool emitted = emit_extracted(run, site, key, prior, false, seed.url, "", got, std::move(content), raw,
                                        charset, &event, nullptr, nullptr, checkpoint);
    record_observation(raw.sha256);
    if (emitted && !options_.stage_items) {
        std::lock_guard<std::mutex> lock(run.mu);
        run.raw.push_back(std::move(raw));
    }
    run.count(site, "ranked_charts_read");
}

void Runner::emit_records(Run& run, const Site& site, const Seed& seed) {
    const auto& mapping = *seed.records;
    const auto& zone = mapping.date_zone.empty() ? site.extraction.timezone : mapping.date_zone;
    const auto& lang = site.extraction.language;
    const auto page_key = "records " + run.spec.watch_id + " " + site.site_id + " " + seed.url;
    const auto projection_scope = "records_projection";
    // Older completions did not include exact event times in the observed item digest.
    const auto projection_revision = "event-fields/1:" + run.spec.digest;
    const auto projection = state_.control_get(projection_scope, page_key);
    const auto saved = state_.page(page_key);
    const auto* held = saved && projection == projection_revision ? &*saved : nullptr;
    Headers headers;
    if (held && held->response_url == seed.url) {
        if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
        if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
    }
    auto got = get(run, site, seed.url, headers);
    if (!got.ok) return;
    const auto& response = got.response;
    {
        std::lock_guard<std::mutex> g(run.mu);
        ++run.list_pages;
    }
    run.count(site, "list_pages");
    const bool direct = direct_response(response, seed.url);
    if (response.status == 304) {
        if (!direct || headers.empty() || response.truncated)
            run.refuse(seed.url, "list_unavailable", "HTTP 304 without a completed projection for the effective URL");
        else run.count(site, "list_not_modified");
        return;
    }
    if (response.status != 200 || response.truncated) {
        run.refuse(seed.url, "list_unavailable", response.truncated ? "records document exceeded the byte limit" :
                   "HTTP " + std::to_string(response.status));
        return;
    }
    RawBody raw{sha256_hex(response.body), response.content_type(), response.body, run.spec.record_source};
    auto save_projection = [&] {
        state_.transaction([&] {
            state_.save_page(page_key, direct ? response.header("etag") : "",
                             direct ? response.header("last-modified") : "", raw.sha256, pacer_.now(),
                             response.final_url);
            state_.control_set(projection_scope, page_key, projection_revision);
        });
    };
    if (held && held->body_sha256 == raw.sha256 && held->response_url == response.final_url) {
        save_projection();
        run.count(site, "list_unchanged");
        return;
    }
    json::Array rows;
    try { rows = records_of(response.body, mapping); }
    catch (const std::invalid_argument& error) { run.refuse(seed.url, "list_unreadable", error.what()); return; }

    // A partially delivered replacement can change rows even if the server later restores
    // the previous document. Clear both markers before writing rows so rollback also rereads it.
    if (saved || projection) state_.transaction([&] {
        state_.save_page(page_key, "", "", "", pacer_.now());
        state_.control_erase(projection_scope, page_key);
    });
    int emitted = 0;
    bool caught_up = true;
    size_t index = 0;
    for (const auto& row : rows) {
        if (options_.cancelled && options_.cancelled()) { caught_up = false; break; }
        const auto row_url = seed.url + "#" + std::to_string(index++);
        if (record_missing(row, mapping)) { run.count(site, "records_skipped"); continue; }
        EventRecord event;
        try { event = read_record(row, mapping, zone, seed.url); }
        catch (const std::invalid_argument& error) { run.refuse(row_url, "record_unreadable", error.what()); continue; }
        {
            std::lock_guard<std::mutex> g(run.mu);
            ++run.candidates;
        }
        const auto key = site.site_id + ":" + event.key;
        auto known = state_.item(run.spec.watch_id, key);
        if (emitted >= site.max_items_per_run) {
            const auto published = event.published ? event.published->iso : "";
            std::vector<std::string> authored;
            if (run.spec.record_source != "ptt") append_http_links(authored, plain_http_links(event.body), 200);
            json::Value links = json::Value::array();
            for (const auto& link : authored) links.push(link);
            if (!known || known->url != event.url ||
                known->content_sha256 != observed_content_digest(event.title, published, event.body, links,
                                                                 event_fields(event))) {
                run.count(site, "deferred");
                caught_up = false;
            }
            continue;
        }
        Extracted ex{event.title, event.published, event.organiser, event.body,
                     lang.empty() ? "und" : lang, lang.empty() ? "undetermined" : "declared", {}, {}, "records"};
        if (emit_extracted(run, site, key, known, false, event.url, "", got, std::move(ex), raw, "utf-8", &event)) {
            ++emitted;
            if (options_.on_items && options_.stage_items && emitted % 2000 == 0) flush(run);
        }
    }
    if (caught_up && !(options_.cancelled && options_.cancelled())) save_projection();
    if (emitted && !options_.stage_items) {
        std::lock_guard<std::mutex> g(run.mu);
        run.raw.push_back(std::move(raw));
    }
}

void Runner::emit_telegram(Run& run, const Site& site, const Seed& seed) {
    const auto& recipe = *seed.telegram;
    const auto& spec = run.spec;
    const auto host = url_host(seed.url);
    Got got;
    got.gate = decisions_.gate(spec.record_source, host, site.terms_decision);
    got.declared_ua = true;
    if (!got.gate.ok || !got.gate.api_terms) {
        run.refuse(seed.url, got.gate.ok ? "api_terms_required" : got.gate.code, got.gate.detail);
        return;
    }
    auto* worker = options_.worker;
    if (!options_.telegram_worker || !worker || !worker->supports("telegram_poll")) {
        run.refuse(seed.url, "telegram_worker_unavailable");
        return;
    }
    const auto scope = telegram_cursor_scope(spec.watch_id, site.site_id, seed);
    const auto saved = state_.control_get("telegram_cursor", scope);
    auto cursor = saved ? json::parse(*saved) : json::Value::object();
    const int limit = std::min({site.max_items_per_run, 500, options_.telegram_room ? options_.telegram_room() : 500});
    if (limit <= 0) {
        run.refuse(seed.url, "telegram_daily_cap");
        return;
    }
    const auto bytes_limit = std::min<long long>(spec.max_body_bytes, 8 << 20);
    const bool public_audio = recipe.audio && options_.telegram_public_audio;
    const bool mission = !options_.page_namespace.empty();
    auto args = json::Value::object();
    args.set("binding", recipe.binding);
    args.set("channels", json::Array(recipe.channels.begin(), recipe.channels.end()));
    args.set("cursor", cursor);
    args.set("partition", scope);
    args.set("mission", mission);
    args.set("audio", public_audio);
    if (public_audio) args.set("audio_bucket", options_.telegram_audio_bucket);
    args.set("policy_host", host);
    args.set("terms_decision", got.gate.decision->id);
    args.set("max_events", limit);
    args.set("max_bytes", bytes_limit);
    args.set("timeout_seconds", recipe.duration_seconds - 0.5);
    int grants = 0;
    bool refused = false;
    auto stopped = [&] { return !refused && options_.cancelled && options_.cancelled(); };
    auto permit = [&](const std::string& method) {
        if (method != "telegram_rpc" || refused || grants >= recipe.rpc_per_run) {
            refused = true;
            return false;
        }
        // The worker runs the session's existing MTProto pacing. The native ledger
        // accounts for every granted operation and applies the shared host quota.
        auto pace = spec.pace;
        if (got.gate.decision->max_rate > 0)
            pace.min_delay = std::max(pace.min_delay, 1.0 / got.gate.decision->max_rate);
        pace.max_delay = std::max(pace.max_delay, pace.min_delay);
        try {
            Pacer::Slot slot(pacer_, host, pace, stopped, [&] {
                if (options_.request_time && options_.request_time() < 0.001)
                    throw HostUnavailable(host, "acquisition_stopped");
            });
            ++grants;
            run.add(host, "requests");
            return true;
        } catch (const HostUnavailable&) {
            refused = true;
            return false;
        }
    };
    json::Value result;
    try {
        result = run.call_worker(*worker, "telegram_poll", std::move(args), recipe.duration_seconds, stopped, permit);
    } catch (const std::exception&) {
        run.refuse(seed.url, "telegram_incomplete", "session worker did not finish the bounded poll");
        return;
    }
    const auto* events = result.find("events");
    const auto outcome = result.str("outcome");
    if (!events || !events->is_array() || events->size() > static_cast<size_t>(limit) ||
        (outcome != "done" && outcome != "deferred" && outcome != "incomplete") ||
        (!grants && events->size()) || json::dump(*events).size() > static_cast<size_t>(bytes_limit)) {
        run.refuse(seed.url, "telegram_invalid_batch");
        return;
    }
    const auto retry = result.integer("retry_after", 0);
    if (retry > 0 && retry <= 31 * 86400) {
        pacer_.throttled(host, spec.pace, 0, std::to_string(retry));
        run.add(host, "throttled");
    }
    if (refused || outcome == "deferred")
        run.refuse(seed.url, "telegram_deferred");
    else if (outcome == "incomplete")
        run.refuse(seed.url, "telegram_incomplete");
    for (const auto& frame : events->as_array()) {
        if (stopped()) break;
        const auto peer = frame.str("peer");
        const auto channel = frame.str("channel");
        const auto position = frame.integer("position", -1);
        const auto previous = cursor.integer(peer, 0);
        const auto* wire = frame.find("item");
        try {
            if (!telegram_peer(peer) || std::find(recipe.channels.begin(), recipe.channels.end(), channel) == recipe.channels.end() ||
                (frame.has("position") && position <= previous) || (!wire && position < 1))
                throw std::invalid_argument("invalid Telegram progress");
            auto advance = [&] {
                if (position > 0) {
                    cursor.set(peer, static_cast<long long>(position));
                    state_.control_set("telegram_cursor", scope, json::dump(cursor));
                }
            };
            if (!wire) {
                advance();
                continue;
            }
            auto item = telegram_record(*wire, peer, recipe);
            const auto message = item.provider.integer("id");
            if (message <= previous || (position > 0 && position != message) ||
                (!public_audio && item.media.has("audio_key")))
                throw std::invalid_argument("invalid Telegram worker item checkpoint");
            const auto raw_bytes = json::dump(item.provider);
            RawBody raw{sha256_hex(raw_bytes), "application/json", raw_bytes, spec.record_source};
            got.response = {};
            got.response.url = got.response.final_url = item.url;
            got.response.headers["content-type"] = "application/json";
            got.response.body = raw_bytes;
            const auto key = "telegram:" + item.item_id;
            const auto known = state_.item(spec.watch_id, key);
            Extracted extracted{item.title, item.published, "", item.body, "und", "undetermined",
                                std::move(item.links), {}, "telegram"};
            if (emit_extracted(run, site, key, known, true, item.url, "", got, std::move(extracted), raw,
                               "utf-8", &item, nullptr, nullptr, advance) && !options_.stage_items) {
                std::lock_guard<std::mutex> lock(run.mu);
                run.raw.push_back(std::move(raw));
            }
        } catch (const std::exception&) {
            run.refuse(seed.url, "telegram_incomplete", "message or checkpoint could not be staged");
            break;
        }
    }
}

void Runner::emit_jetstream(Run& run, const Site& site, const Seed& seed) {
    const auto& recipe = *seed.jetstream;
    const auto& spec = run.spec;
    const auto host = url_host(seed.url);
    const auto state_watch = bluesky_state_watch(spec, site);
    const auto item_limit = options_.jetstream_room ? std::min(site.max_items_per_run, options_.jetstream_room(site)) :
                                                     site.max_items_per_run;
    if (item_limit <= 0) {
        run.refuse(seed.url, "jetstream_daily_cap");
        return;
    }
    Got got;
    got.gate = decisions_.gate(spec.record_source, host, site.terms_decision);
    got.declared_ua = true;
    const auto profile_host = url_host(recipe.profile_url);
    const auto profile_gate = decisions_.gate(spec.record_source, profile_host, recipe.profile_terms_decision);
    auto allowed = [&](const Gate& gate, const std::string& url) {
        if (!gate.ok) run.refuse(url, gate.code, gate.detail);
        else if (!gate.api_terms) run.refuse(url, "api_terms_required");
        return gate.ok && gate.api_terms;
    };
    if (!allowed(got.gate, seed.url) || !allowed(profile_gate, recipe.profile_url)) return;
    if (!transport_.text_streams()) {
        run.refuse(seed.url, "text_stream_unavailable");
        return;
    }

    // These are public API requests. Use the existing no-redirect/no-record API path without
    // credentials or units. Only admitted post messages enter the outbox and optional raw store.
    Seed profile_endpoint;
    profile_endpoint.url = recipe.profile_url;
    profile_endpoint.api.emplace().cursor_parameter = "actor";
    std::map<std::string, json::Value> profiles;
    auto read_profile = [&](const std::string& actor, bool refresh = false) -> const json::Value& {
        if (auto known = profiles.find(actor); !refresh && known != profiles.end()) return known->second;
        Response response;
        if (!paced(run, site, api_url(profile_endpoint, actor), {}, response, false, profile_gate,
                   true, nullptr, nullptr, 0, &profile_endpoint))
            throw FetchError("AppView request deferred");
        switch (response.status) {
            case 400: case 401: case 403: case 404: case 410:
                run.count(site, "jetstream_profiles_gone", 1);
                return profiles.insert_or_assign(actor, json::Value()).first->second;
            case 200: break;
            default: throw FetchError("AppView profile unavailable");
        }
        if (response.truncated) throw FetchError("AppView profile exceeded the byte limit");
        const auto profile = json::parse(response.body);
        if (!bluesky_did(profile.str("did")) || (bluesky_did(actor) && profile.str("did") != actor))
            throw FetchError("AppView returned an invalid profile identity");
        auto cached = json::Value::object();
        for (const auto* name : {"did", "handle", "followersCount", "followsCount", "postsCount"})
            if (const auto* value = profile.find(name)) cached.set(name, *value);
        return profiles.insert_or_assign(actor, std::move(cached)).first->second;
    };

    const auto scope = bluesky_scope(state_watch, site.site_id, seed);
    const auto saved = state_.control_get("jetstream_cursor", scope);
    int64_t cursor = std::max<int64_t>(0, static_cast<int64_t>((pacer_.now() - recipe.lookback_seconds) * 1000000));
    std::set<std::string> at_cursor;
    if (saved) {
        const auto position = json::parse(*saved);
        cursor = position.integer("time_us", -1);
        const auto* digests = position.find("events");
        if (cursor < 0 || !digests || !digests->is_array()) throw FetchError("invalid Jetstream checkpoint");
        for (const auto& digest : digests->as_array()) at_cursor.insert(digest.as_string());
    }
    bool dirty = !saved;
    auto persist = [&] {
        json::Value position = json::Value::object();
        position.set("time_us", static_cast<long long>(cursor));
        json::Array digests;
        for (const auto& digest : at_cursor) digests.push_back(digest);
        position.set("events", std::move(digests));
        state_.control_set("jetstream_cursor", scope, json::dump(position));
    };
    auto advance = [&](int64_t position, const std::string& digest) {
        if (position > cursor) {
            cursor = position;
            at_cursor.clear();
        }
        if (at_cursor.size() >= 10000) throw FetchError("too many Jetstream messages share one timestamp");
        at_cursor.insert(digest);
        dirty = true;
    };
    try {
        std::set<std::string> dids;
        for (const auto& actor : recipe.actors) {
            if (bluesky_did(actor)) dids.insert(actor);
            else if (const auto& profile = read_profile(actor); !profile.is_null()) dids.insert(profile.str("did"));
        }
        if (dids.empty() && !recipe.actors.empty()) {
            run.refuse(seed.url, "jetstream_watchlist_unresolved");
            return;
        }
        {
            // A successful check belongs to this exact endpoint and terms decision in this run.
            // Each shard still opens its own paced WebSocket with a guarded public address.
            auto& check = run.jetstream_preflight(seed.url, got.gate.decision->id);
            std::lock_guard<std::mutex> lock(check.mu);
            if (!check.accepted) {
                Seed endpoint;
                endpoint.url = seed.url;
                endpoint.api.emplace();
                Response preflight;
                if (!paced(run, site, seed.url, {}, preflight, false, got.gate, true, nullptr, nullptr, 0, &endpoint))
                    return;
                if (preflight.status != 200 && preflight.status != 400 && preflight.status != 426) {
                    run.refuse(seed.url, "jetstream_preflight_refused", "HTTP " + std::to_string(preflight.status));
                    return;
                }
                check.accepted = true;
            }
        }
        if (dirty) {
            persist();
            dirty = false;
        }
        StreamRequest request;
        request.url = bluesky_subscription(seed.url, {dids.begin(), dids.end()}, std::max<int64_t>(0, cursor - 1));
        request.connect_seconds = spec.timeout_seconds;
        request.duration_seconds = recipe.duration_seconds;
        request.idle_seconds = recipe.idle_seconds;
        request.max_message_bytes = std::min<size_t>(spec.max_body_bytes, 256 * 1024);
        request.request_time = options_.request_time;
        request.cancelled = options_.cancelled;
        Pace pace = spec.pace;
        if (got.gate.decision && got.gate.decision->max_rate > 0) {
            pace.min_delay = std::max(pace.min_delay, 1.0 / got.gate.decision->max_rate);
            pace.max_delay = std::max(pace.max_delay, pace.min_delay);
        }
        StreamOpen opened;
        {
            Pacer::Slot slot(pacer_, host, pace, options_.cancelled);
            run.add(host, "requests");
            opened = transport_.open_text_stream(request);
        }
        if (opened.status) run.put(host, "last_status", opened.status);
        if (!opened.connection) {
            if (std::find(pace.throttle_statuses.begin(), pace.throttle_statuses.end(), opened.status) != pace.throttle_statuses.end()) {
                pacer_.throttled(host, pace, 0, opened.retry_after);
                run.add(host, "throttled");
            } else if (opened.status == 401 || opened.status == 403 || opened.status == 451) {
                pacer_.blocked(host, pace, "http_" + std::to_string(opened.status), opened.status);
            }
            if (opened.status) run.refuse(seed.url, "jetstream_upgrade_refused", "HTTP " + std::to_string(opened.status));
            return;
        }
        std::vector<Regex> patterns;
        for (const auto& pattern : recipe.body_patterns) patterns.emplace_back(pattern);
        int emitted = 0, processed = 0;
        while (emitted < item_limit && processed < recipe.events_per_run) {
            const auto message = opened.connection->next();
            if (!message) break;
            const std::string bytes(*message);
            json::Value event;
            try {
                event = json::parse(bytes);
            } catch (const std::runtime_error&) {
                ++processed;
                run.count(site, "jetstream_malformed_events", 1);
                continue;
            }
            const auto position = event.integer("time_us", -1);
            if (position < 0) {
                ++processed;
                run.count(site, "jetstream_malformed_events", 1);
                continue;
            }
            if (position < cursor) continue;
            const auto hash = sha256_hex(bytes);
            if (position == cursor && at_cursor.contains(hash)) continue;
            ++processed;
            const auto did = event.str("did");
            std::optional<EventRecord> item;
            try {
                if (dids.empty() || dids.contains(did)) item = bluesky_post(event, recipe, patterns);
            } catch (const std::invalid_argument&) {
                run.count(site, "jetstream_malformed_events", 1);
            }
            if (!item) {
                advance(position, hash);
                continue;
            }
            const bool needs_handle = !recipe.actors.empty() &&
                std::find(recipe.actors.begin(), recipe.actors.end(), did) == recipe.actors.end();
            const auto& profile = read_profile(did, needs_handle);
            const auto resolved_handle = ascii_lower(profile.str("handle"));
            if (profile.is_null() || (needs_handle &&
                std::find(recipe.actors.begin(), recipe.actors.end(), resolved_handle) == recipe.actors.end())) {
                advance(position, hash);
                continue;
            }
            if (options_.cancelled && options_.cancelled()) break;
            bluesky_profile(*item, profile);
            got.response = {};
            got.response.url = item->url;
            got.response.final_url = item->url;
            got.response.status = 101;
            got.response.headers["content-type"] = "application/json";
            got.response.body = bytes;
            RawBody raw{hash, "application/json", bytes, spec.record_source};
            Extracted extracted{item->title, item->published, "", item->body,
                                item->language.empty() ? "und" : item->language,
                                item->language.empty() ? "undetermined" : "declared",
                                std::move(item->links), {}, "jetstream"};
            const auto key = "bluesky:" + item->item_id;
            const auto known = state_.item(state_watch, key);
            if (emit_extracted(run, site, key, known, true, item->url, "", got, std::move(extracted), raw,
                               "utf-8", &*item, nullptr, nullptr, [&] {
                    advance(position, hash);
                    persist();
                })) {
                ++emitted;
                if (!options_.stage_items) {
                    std::lock_guard<std::mutex> lock(run.mu);
                    run.raw.push_back(std::move(raw));
                }
                if (options_.on_items && options_.stage_items && emitted % 200 == 0) flush(run);
            }
            dirty = false;
        }
        run.count(site, "jetstream_events", processed);
    } catch (const HostUnavailable& error) {
        run.refuse(seed.url, "jetstream_deferred", error.reason());
    } catch (const FetchError& error) {
        run.refuse(seed.url, "jetstream_incomplete", error.what());
    } catch (const std::exception&) {
        // A wire or destination error leaves the last successful outbox commit authoritative.
        run.refuse(seed.url, "jetstream_incomplete", "stream processing interrupted");
        return;
    }
    if (dirty) persist();
}

void Runner::emit_api(Run& run, const Site& site, const Seed& seed, int& emitted, int& pages) {
    const auto& api = *seed.api;
    const auto& mapping = *seed.records;
    const auto& spec = run.spec;
    const bool discord = spec.record_source == "discord";
    if (discord && !dynamic_cast<ReplayTransport*>(&transport_)) {
        run.refuse(seed.url, "discord_structured_replay_only");
        return;
    }
    const auto& zone = mapping.date_zone.empty() ? site.extraction.timezone : mapping.date_zone;
    const auto& lang = site.extraction.language;
    Got got;
    got.gate = decisions_.gate(spec.record_source, url_host(seed.url), site.terms_decision);
    if (!got.gate.ok) {
        run.refuse(seed.url, got.gate.code, got.gate.detail);
        return;
    }
    if (!got.gate.api_terms) {
        run.refuse(seed.url, "api_terms_required", "the endpoint requires an API terms decision");
        return;
    }
    const auto credential = api_credential(api);
    if (!credential) {
        run.refuse(seed.url, "api_credential_unavailable");
        return;
    }
    const auto checkpoint = sha256_hex(spec.watch_id + "\n" + spec.digest + "\n" + site.site_id + "\n" + seed.url);
    const auto saved = state_.control_get("api_progress", checkpoint);
    auto progress = saved ? json::parse(*saved) : json::Value::object();
    if (!progress.has("seen")) progress.set("seen", json::Value::array());
    std::set<std::string> seen;
    for (const auto& token : progress.find("seen")->as_array()) seen.insert(token.as_string());
    auto persist = [&] {
        state_.transaction([&] {
            state_.control_set("api_progress", checkpoint, json::dump(progress));
            state_.control_erase("api_committed_row", checkpoint);
        });
    };
    auto stopped = [&] { return options_.cancelled && options_.cancelled(); };
    while (pages < site.max_pages_per_run && emitted < site.max_items_per_run && !stopped()) {
        const auto cursor = progress.str("cursor");
        Response& response = got.response;
        if (!progress.has("body")) {
            const auto url = api_url(seed, cursor);
            // The request remains on the configured HTTPS endpoint. Headers are never sent on a redirect.
            if (!paced(run, site, url, credential->headers, response, false, got.gate, true, nullptr, nullptr, 0, &seed))
                return;
            if (!cursor.empty() && api_cursor_expired(api, response.status, response.body)) {
                progress = json::Value::object();
                persist();
                run.refuse(seed.url, "api_cursor_reset", "the provider expired the cursor");
                return;
            }
            if (response.status != 200 || response.truncated) {
                run.refuse(seed.url, "api_page_unavailable",
                           response.truncated ? "response exceeded the byte limit" : "HTTP " + std::to_string(response.status));
                return;
            }
            if (!credential->secret.empty() && response.body.find(credential->secret) != std::string::npos) {
                run.refuse(seed.url, "api_response_refused", "response reflected its credential");
                return;
            }
            if (utf8_sanitize(response.body) != response.body) {
                run.refuse(seed.url, "api_page_unreadable", "response is not UTF-8");
                return;
            }
            response.headers.clear();
            response.headers["content-type"] = "application/json";
        } else {
            response = {};
            response.status = 200;
            response.body = progress.str("body");
            response.headers["content-type"] = progress.str("type");
        }
        response.url = response.final_url = seed.url;
        json::Array rows;
        std::string next;
        try {
            const auto document = json::parse(starts_with(response.body, "\xEF\xBB\xBF")
                                                  ? response.body.substr(3) : response.body);
            rows = records_in(document, mapping);
            if (!api.cursor_path.empty()) {
                const auto tokens = record_fields(document, api.cursor_path, false);
                if (!tokens.empty() && !tokens.front()->is_null()) {
                    if (!tokens.front()->is_string() || tokens.front()->as_string().size() > 2048)
                        throw std::invalid_argument("invalid API cursor");
                    next = tokens.front()->as_string();
                }
            }
        } catch (const std::exception&) {
            run.refuse(seed.url, "api_page_unreadable", "JSON rows or cursor do not match the recipe");
            return;
        }
        const RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
        // Bind the compact checkpoint before staging rows. A legacy writer may advance
        // the page without updating the binding, so the cursor and body must still match.
        const auto row_binding = sha256_hex(cursor + "\n" + raw.sha256);
        if (!progress.has("body") || progress.str("row_binding") != row_binding) {
            progress.set("body", response.body);
            progress.set("type", raw.content_type);
            progress.set("row_binding", row_binding);
            persist();
        }
        ++pages;
        run.count(site, "api_pages");
        {
            std::lock_guard<std::mutex> guard(run.mu);
            ++run.list_pages;
        }
        auto row_offset = progress.integer("row");
        if (const auto committed = state_.control_get("api_committed_row", checkpoint))
            row_offset = std::max(row_offset, json::parse(*committed).as_int());
        if (row_offset < 0 || static_cast<size_t>(row_offset) > rows.size()) {
            run.refuse(seed.url, "api_page_unreadable", "invalid saved row checkpoint");
            return;
        }
        auto offset = static_cast<size_t>(row_offset);
        for (; offset < rows.size() && emitted < site.max_items_per_run && !stopped(); ++offset) {
            const auto& row = rows[offset];
            if (record_missing(row, mapping)) continue;
            EventRecord event;
            try { event = read_record(row, mapping, zone, seed.url); }
            catch (const std::invalid_argument&) {
                run.refuse(seed.url, "record_unreadable", "API row does not match the mapping");
                continue;
            }
            if (discord && !site.allows_discord_public_url(event.url)) {
                run.refuse(seed.url, "discord_public_page_out_of_scope");
                continue;
            }
            {
                std::lock_guard<std::mutex> guard(run.mu);
                ++run.candidates;
            }
            const auto key = site.site_id + ":" + event.key;
            const auto known = state_.item(spec.watch_id, key);
            if (known && starts_with(known->content_sha256, "withdrawn:")) {
                std::lock_guard<std::mutex> guard(run.mu);
                ++run.unchanged;
                continue;
            }
            Extracted extracted{event.title, event.published, event.organiser, event.body,
                                lang.empty() ? "und" : lang, lang.empty() ? "undetermined" : "declared",
                                std::move(event.links), {}, "api"};
            auto advance = [&] { state_.control_set("api_committed_row", checkpoint, std::to_string(offset + 1)); };
            if (emit_extracted(run, site, key, known, false, event.url, "", got, std::move(extracted), raw,
                               "utf-8", &event, nullptr, nullptr, advance)) {
                ++emitted;
                if (options_.on_items && options_.stage_items && emitted % 2000 == 0) flush(run);
            }
        }
        if (offset < rows.size()) {
            progress.set("row", offset);
            persist();
            run.count(site, "api_pending_rows", static_cast<int>(rows.size() - offset));
            return;
        }
        const auto next_key = next.empty() ? "" : sha256_hex(next);
        if (!next.empty() && (next == cursor || seen.count(next_key) || seen.size() >= 10000)) {
            run.refuse(seed.url, "api_cursor_exhausted", "cursor repeated or exceeded the traversal limit");
            next.clear();
        }
        progress.erase("body");
        progress.erase("type");
        progress.erase("row");
        progress.erase("row_binding");
        if (next.empty()) {
            progress = json::Value::object();
            persist();
            return;
        }
        progress.set("cursor", next);
        progress.find("seen")->push(next_key);
        seen.insert(next_key);
        persist();
    }
}

struct Runner::YoutubeVideoBatch {
    Got got;
    RawBody raw;
    std::map<std::string, EventRecord> items;
};

bool Runner::fetch_youtube_api(Run& run, const Site& site, const YoutubeAtomRecipe::VideoRecipe& plan,
                               const std::string& endpoint, const std::string& query, Got& got, json::Array& rows) {
    got.gate = decisions_.gate(run.spec.record_source, url_host(endpoint), plan.terms_decision);
    if (!got.gate.ok || !got.gate.api_terms) {
        run.refuse(endpoint, got.gate.ok ? "api_terms_required" : got.gate.code, got.gate.detail);
        return false;
    }
    const auto credential = api_credential(plan.api);
    if (!credential) { run.refuse(endpoint, "api_credential_unavailable"); return false; }
    Seed base;
    base.url = endpoint;
    base.api = plan.api;
    auto& response = got.response;
    if (!paced(run, site, endpoint + query, credential->headers, response, false, got.gate,
               true, nullptr, nullptr, 0, &base)) return false;
    if (response.status != 200 || response.truncated) {
        run.refuse(endpoint, "api_page_unavailable", response.truncated ? "response exceeded the byte limit" :
                   "HTTP " + std::to_string(response.status));
        return false;
    }
    if (response.body.find(credential->secret) != std::string::npos || utf8_sanitize(response.body) != response.body) {
        run.refuse(endpoint, "api_response_refused", "YouTube API response cannot be retained");
        return false;
    }
    try {
        auto document = json::parse(response.body);
        auto* items = document.find("items");
        if (!items || !items->is_array()) throw std::invalid_argument("invalid items array");
        rows = std::move(items->as_array());
    } catch (const std::exception&) {
        run.refuse(endpoint, "api_page_unreadable", "YouTube enrichment response has an invalid shape");
        return false;
    }
    response.url = response.final_url = endpoint;
    response.headers = {{"content-type", "application/json"}};
    got.ok = true;
    return true;
}

std::optional<json::Value> Runner::youtube_channel_info(Run& run, const Site& site, const YoutubeAtomRecipe& recipe) {
    const auto& plan = *recipe.enrichment;
    auto gate = decisions_.gate(run.spec.record_source, url_host(plan.channels_url), plan.terms_decision);
    if (!gate.ok || !gate.api_terms) {
        run.refuse(plan.channels_url, gate.ok ? "api_terms_required" : gate.code, gate.detail);
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(run.youtube_channel_mu);
    const auto scope = youtube_channel_cache_scope(plan);
    const auto cutoff = pacer_.now() - plan.channel_cache_seconds;
    auto cached = [&](const std::string& channel) -> std::optional<json::Value> {
        const auto snapshot = state_.control_get("youtube_channels", scope + channel);
        if (!snapshot) return std::nullopt;
        auto entry = json::parse(*snapshot);
        if (entry.find("fetched_at")->as_number() <= cutoff) return std::nullopt;
        return *entry.find("profile");
    };
    if (auto wanted = cached(recipe.channel_id)) return wanted;
    std::vector<std::string> ids{recipe.channel_id};
    for (const auto& peer : run.spec.sites) {
        if (ids.size() >= 50) break;
        for (const auto& seed : peer.seeds) {
            if (ids.size() >= 50) break;
            if (!seed.youtube_atom || seed.youtube_atom->channel_id == recipe.channel_id ||
                seed.youtube_atom->enrichment != recipe.enrichment) continue;
            if (!cached(seed.youtube_atom->channel_id)) ids.push_back(seed.youtube_atom->channel_id);
        }
    }
    Got got;
    json::Array rows;
    if (!fetch_youtube_api(run, site, plan, plan.channels_url,
                          "?part=snippet%2Cstatistics&id=" + join(ids, "%2C") + "&maxResults=50", got, rows))
        return std::nullopt;
    std::map<std::string, json::Value> profiles;
    for (const auto& row : rows) {
        const auto id = row.str("id");
        if (std::find(ids.begin(), ids.end(), id) != ids.end()) profiles.emplace(id, youtube_channel_profile(row));
    }
    const auto fetched = pacer_.now();
    state_.transaction([&] {
        for (const auto& id : ids) {
            auto entry = json::Value::object();
            entry.set("fetched_at", fetched);
            auto found = profiles.find(id);
            entry.set("profile", found == profiles.end() ? json::Value::object() : found->second);
            state_.control_set("youtube_channels", scope + id, json::dump(entry));
        }
    });
    run.count(site, "youtube_channel_batches");
    auto wanted = profiles.find(recipe.channel_id);
    return wanted == profiles.end() ? json::Value::object() : wanted->second;
}

bool Runner::fetch_youtube_videos(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                                  const std::vector<std::string>& ids, int& batches, YoutubeVideoBatch& batch) {
    const auto& plan = *recipe.enrichment;
    auto channel = youtube_channel_info(run, site, recipe);
    json::Array rows;
    if (!channel || !fetch_youtube_api(run, site, plan, plan.videos_url,
            "?part=snippet%2Cstatistics%2CrecordingDetails%2CcontentDetails&id=" + join(ids, "%2C"), batch.got, rows)) {
        batches = 0;
        return false;
    }
    --batches;
    const auto& body = batch.got.response.body;
    batch.raw = {sha256_hex(body), batch.got.response.content_type(), body, run.spec.record_source};
    const double fetched = pacer_.now();
    for (const auto& row : rows) {
        const auto id = row.str("id");
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) continue;
        if (auto item = youtube_video_record(row, *channel, recipe)) {
            item->fetched_at = fetched;
            batch.items.emplace(id, std::move(*item));
        }
    }
    run.count(site, "youtube_video_batches");
    return true;
}

void Runner::schedule_youtube_comments(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                                       const EventRecord& item, bool known) {
    if (!recipe.comments) return;
    auto visit = youtube_comment_schedule(*recipe.comments, item, pacer_.now(), known, !options_.page_namespace.empty());
    if (visit.is_null()) return;
    const auto scope = youtube_channel_scope(run.spec, site, recipe);
    state_.queue_youtube_visit(scope, item.item_id, visit.find("times")->as_array().front().as_number(), json::dump(visit));
}

bool Runner::emit_youtube_video(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                                const YoutubeVideoBatch& batch, EventRecord& item, const std::optional<SeenItem>& known) {
    schedule_youtube_comments(run, site, recipe, item, known.has_value());
    Extracted extracted{item.title, item.published, "", item.body, item.language.empty() ? "und" : item.language,
                        item.language.empty() ? "undetermined" : "declared", std::move(item.links), {}, "youtube_videos"};
    const auto scope = youtube_video_scope(run.spec, recipe);
    return emit_extracted(run, site, "youtube:" + item.item_id, known, false, item.url, "", batch.got,
                          std::move(extracted), batch.raw, "utf-8", &item, nullptr, nullptr,
                          [&] { state_.finish_youtube_video(scope, item.item_id, true); });
}

void Runner::emit_youtube_backlog(Run& run, const Site& site, const YoutubeAtomRecipe& recipe, int& emitted, int& batches) {
    const auto scope = youtube_video_scope(run.spec, recipe);
    while (batches && emitted < site.max_items_per_run && !(options_.cancelled && options_.cancelled())) {
        const auto ids = state_.due_youtube_videos(scope, pacer_.now(), std::min(50, site.max_items_per_run - emitted));
        if (ids.empty()) break;
        YoutubeVideoBatch batch;
        if (!fetch_youtube_videos(run, site, recipe, ids, batches, batch)) break;
        const int previous = emitted;
        for (const auto& id : ids) {
            if (options_.cancelled && options_.cancelled()) break;
            auto found = batch.items.find(id);
            if (found == batch.items.end()) { state_.finish_youtube_video(scope, id, false); continue; }
            const auto known = state_.item(run.spec.watch_id, "youtube:" + id);
            if (emit_youtube_video(run, site, recipe, batch, found->second, known)) {
                ++emitted;
                run.count(site, "youtube_enriched_backlog");
            }
        }
        if (emitted > previous && !options_.stage_items) {
            std::lock_guard<std::mutex> guard(run.mu);
            run.raw.push_back(std::move(batch.raw));
        }
        if (options_.on_items && options_.stage_items && emitted / 2000 > previous / 2000) flush(run);
    }
}

void Runner::emit_youtube_atom(Run& run, const Site& site, const Seed& seed, int& emitted, int& video_batches) {
    const auto& spec = run.spec;
    const auto& recipe = *seed.youtube_atom;
    const auto video_scope = youtube_video_scope(spec, recipe);
    const auto key = sha256_hex(spec.watch_id + "\n" + spec.digest + "\n" + site.site_id + "\n" + seed.url);
    const auto page_key = "youtube_atom " + key;
    const auto saved = state_.control_get("youtube_atom_pending", key);
    auto progress = saved ? json::parse(*saved) : json::Value::object();
    Got got;
    if (!progress.has("body")) {
        Headers headers;
        if (const auto held = state_.page(page_key); held && held->response_url == seed.url) {
            if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
            if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
        }
        got = get(run, site, seed.url, headers, true);
        if (!got.ok) return;
        if (got.response.status == 304) {
            if (headers.empty() || got.response.truncated || !direct_response(got.response, seed.url))
                run.refuse(seed.url, "list_unavailable", "HTTP 304 without a completed feed for the effective URL");
            else run.count(site, "list_not_modified");
            return;
        }
        if (got.response.status != 200 || got.response.truncated) {
            run.refuse(seed.url, "list_unavailable", got.response.truncated ? "feed exceeded the byte limit" :
                       "HTTP " + std::to_string(got.response.status));
            return;
        }
        if (utf8_sanitize(got.response.body) != got.response.body) {
            run.refuse(seed.url, "list_unreadable", "YouTube channel feed is not UTF-8");
            return;
        }
        progress.set("fetched_at", pacer_.now());
    } else {
        const auto final_url = progress.str("final_url");
        auto source = decisions_.gate(spec.record_source, url_host(seed.url), site.terms_decision);
        got.gate = decisions_.gate(spec.record_source, url_host(final_url), site.terms_decision);
        const auto& refusal = source.ok ? got.gate : source;
        if (!refusal.ok) {
            run.refuse(seed.url, refusal.code, refusal.detail);
            return;
        }
        got.overridden = progress.find("overridden")->as_bool();
        if (got.overridden && !got.gate.robots_override) {
            run.refuse(seed.url, "robots_disallowed", "the saved feed used a robots override");
            return;
        }
        got.response.url = seed.url;
        got.response.final_url = final_url;
        got.response.status = 200;
        got.response.body = progress.str("body");
        for (const auto* name : {"content-type", "etag", "last-modified"})
            if (auto value = progress.str(name); !value.empty()) got.response.headers[name] = value;
    }

    const auto& response = got.response;
    const RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
    std::vector<EventRecord> rows;
    try { rows = youtube_atom_records(response.body, recipe); }
    catch (const std::invalid_argument& error) {
        run.refuse(seed.url, "list_unreadable", error.what());
        return;
    }
    if (!progress.has("body")) {
        progress.set("body", response.body);
        progress.set("final_url", response.final_url);
        progress.set("overridden", got.overridden);
        progress.set("content-type", response.header("content-type"));
        if (direct_response(response, seed.url)) {
            progress.set("validator_url", seed.url);
            progress.set("etag", response.header("etag"));
            progress.set("last-modified", response.header("last-modified"));
        }
        state_.control_set("youtube_atom_pending", key, json::dump(progress));
    }
    {
        std::lock_guard<std::mutex> guard(run.mu);
        ++run.list_pages;
    }
    run.count(site, "list_pages");
    bool stored_atom = false;
    size_t offset = static_cast<size_t>(progress.integer("row"));
    while (offset < rows.size() && emitted < site.max_items_per_run) {
        if (options_.cancelled && options_.cancelled()) break;
        const auto start = offset;
        const int previous = emitted;
        const auto end = std::min(rows.size(), offset + static_cast<size_t>(std::min(50, site.max_items_per_run - emitted)));
        std::vector<std::string> ids;
        std::vector<bool> was_enriched(end - start);
        if (recipe.enrichment) {
            const double now = pacer_.now();
            for (size_t i = start; i < end; ++i) {
                const auto& row = rows[i];
                const auto work = state_.queue_youtube_video(video_scope, row.item_id, youtube_video_signature(row), now);
                was_enriched[i - start] = work.enriched;
                if (work.due >= 0 && work.due <= now) ids.push_back(row.item_id);
            }
        }
        YoutubeVideoBatch batch;
        const bool enriched = video_batches > 0 && !ids.empty() && fetch_youtube_videos(run, site, recipe, ids, video_batches, batch);
        bool stored_video = false;
        for (; offset < end && !(options_.cancelled && options_.cancelled()); ++offset) {
            auto& event = rows[offset];
            {
                std::lock_guard<std::mutex> guard(run.mu);
                ++run.candidates;
            }
            const auto item_key = "youtube:" + event.item_id;
            const auto known = state_.item(spec.watch_id, item_key);
            const auto richer = batch.items.find(event.item_id);
            if (richer != batch.items.end()) {
                if (emit_youtube_video(run, site, recipe, batch, richer->second, known)) {
                    ++emitted;
                    stored_video = true;
                }
                continue;
            }
            if (enriched && std::find(ids.begin(), ids.end(), event.item_id) != ids.end())
                state_.finish_youtube_video(video_scope, event.item_id, false);
            schedule_youtube_comments(run, site, recipe, event, known.has_value());
            if (was_enriched[offset - start]) continue;
            if (known && starts_with(known->content_sha256, "youtube-video:")) continue;
            if (!recipe.enrichment && known) {
                auto prior = state_.youtube_video(video_scope, event.item_id);
                if (prior && prior->enriched) continue;
            }
            event.fetched_at = progress.find("fetched_at")->as_number();
            Extracted extracted{event.title, event.published, "", event.body, "und", "undetermined",
                                std::move(event.links), {}, "youtube_atom"};
            if (emit_extracted(run, site, item_key, known, false, event.url, "", got, std::move(extracted), raw, "utf-8", &event)) {
                ++emitted;
                stored_atom = true;
            }
        }
        if (stored_video && !options_.stage_items) {
            std::lock_guard<std::mutex> guard(run.mu);
            run.raw.push_back(std::move(batch.raw));
        }
        if (options_.on_items && options_.stage_items && emitted / 2000 > previous / 2000) flush(run);
    }
    if (offset < rows.size()) {
        progress.set("row", offset);
        state_.control_set("youtube_atom_pending", key, json::dump(progress));
        run.count(site, "deferred", static_cast<int>(rows.size() - offset));
    } else {
        state_.transaction([&] {
            const bool bound = progress.str("validator_url") == seed.url;
            state_.save_page(page_key, bound ? response.header("etag") : "",
                             bound ? response.header("last-modified") : "", raw.sha256, pacer_.now(),
                             bound ? seed.url : "");
            state_.control_set("youtube_atom_pending", key, "{}");
            auto window = json::Value::array();
            for (const auto& item : rows) window.push(item.item_id);
            state_.control_set("youtube_atom_window", video_scope, json::dump(window));
        });
    }
    if (stored_atom && !options_.stage_items) {
        std::lock_guard<std::mutex> guard(run.mu);
        run.raw.push_back(raw);
    }
}

void Runner::emit_youtube_comments(Run& run) {
    if (run.spec.record_source != "youtube" || (options_.cancelled && options_.cancelled())) return;
    struct Route {
        const Site& site;
        const YoutubeAtomRecipe& recipe;
        std::string scope;
        int emitted = 0;
        bool deferred = false;
    };
    struct Due {
        size_t route;
        double due;
        std::string video;
    };
    std::vector<Route> routes;
    std::vector<Due> visits;
    const double now = pacer_.now();
    for (const auto& site : run.spec.sites) {
        for (const auto& seed : site.seeds) {
            if (!seed.youtube_atom || !seed.youtube_atom->comments) continue;
            const auto& recipe = *seed.youtube_atom;
            auto scope = youtube_channel_scope(run.spec, site, recipe);
            auto ready = state_.due_youtube_visits(scope, now, recipe.comments->videos_per_run);
            if (ready.empty()) continue;
            for (auto& [due, video] : ready) visits.push_back({routes.size(), due, std::move(video)});
            routes.push_back({site, recipe, std::move(scope)});
        }
    }
    std::sort(visits.begin(), visits.end(), [&](const Due& a, const Due& b) {
        const auto priority_a = routes[a.route].recipe.comments->priority;
        const auto priority_b = routes[b.route].recipe.comments->priority;
        if (priority_a != priority_b) return priority_a;
        return std::tie(a.due, a.video) < std::tie(b.due, b.video);
    });
    if (visits.empty()) return;
    int delivery_room = options_.youtube_comment_room ? options_.youtube_comment_room() : INT_MAX;
    for (const auto& visit : visits) {
        if (options_.cancelled && options_.cancelled()) break;
        auto& route = routes[visit.route];
        const auto& plan = *route.recipe.comments;
        if (route.deferred || route.emitted >= plan.items_per_run) continue;
        const int remaining = std::min(plan.items_per_run - route.emitted, delivery_room);
        if (!remaining) { run.count(route.site, "youtube_comment_delivery_deferred"); break; }
        const auto before = route.emitted;
        try {
            route.deferred = !visit_youtube_comments(run, route.site, route.recipe, route.scope, visit.video,
                                                     route.emitted, route.emitted + remaining);
        } catch (const std::exception& e) {
            run.refuse(plan.threads_url, "youtube_comments_failed", e.what());
            route.deferred = true;
        }
        delivery_room -= route.emitted - before;
    }
}

bool Runner::visit_youtube_comments(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                                    const std::string& scope, const std::string& video, int& emitted, int limit) {
    const auto& plan = *recipe.comments;
    const auto& spec = run.spec;
    auto visit = json::parse(state_.youtube_visit(scope, video));
    auto& schedule = visit.find("times")->as_array();
    auto& progress = *visit.find("progress");
    if (progress.str("recipe") != spec.digest) {
        progress = json::Value::object();
        progress.set("recipe", spec.digest);
        progress.set("parents", json::Value::array());
    }
    auto save = [&](double due) { state_.save_youtube_visit(scope, video, due, json::dump(visit)); };
    bool finished = false, closed = false;
    while (emitted < limit && !(options_.cancelled && options_.cancelled())) {
        // Extra pages of replies belong to the current thread page and precede the next one.
        const bool replies = progress.find("parents")->size() && progress.integer("reply_pages") < plan.reply_pages_per_visit;
        if (!replies && progress.integer("thread_pages") > 0 &&
            (progress.str("thread_cursor").empty() || progress.integer("thread_pages") >= plan.pages_per_visit)) {
            finished = true;
            break;
        }
        const std::string parent = replies ? progress.find("parents")->as_array().front().as_string() : "";
        const char* cursor_field = replies ? "reply_cursor" : "thread_cursor";
        const char* pages_field = replies ? "reply_pages" : "thread_pages";
        const auto cursor = progress.str(cursor_field);
        Seed endpoint;
        endpoint.url = replies ? plan.replies_url : plan.threads_url;
        endpoint.api = plan.api;
        const auto host = url_host(endpoint.url);
        Got got;
        got.gate = decisions_.gate(spec.record_source, host, plan.terms_decision);
        if (!got.gate.ok || !got.gate.api_terms) {
            run.refuse(endpoint.url, got.gate.ok ? "api_terms_required" : got.gate.code, got.gate.detail);
            return false;
        }
        auto& response = got.response;
        const bool saved = progress.has("body");
        if (saved) {
            response.status = 200;
            response.body = progress.str("body");
        } else {
            const auto credential = api_credential(plan.api);
            if (!credential) { run.refuse(endpoint.url, "api_credential_unavailable"); return false; }
            auto query = endpoint;
            query.url += replies ? "?part=snippet&parentId=" + parent : "?part=snippet%2Creplies&videoId=" + video + "&order=time";
            query.url += "&maxResults=100&textFormat=plainText";
            if (!paced(run, site, api_url(query, cursor), credential->headers, response,
                       false, got.gate, true, nullptr, nullptr, 0, &endpoint)) return false;
            if (!cursor.empty() && api_cursor_expired(plan.api, response.status, response.body)) {
                progress.erase(cursor_field);
                if (!replies) progress.set(pages_field, 0);
                save(pacer_.now() + 60);
                run.refuse(endpoint.url, "api_cursor_reset", "the provider expired a YouTube comment cursor");
                return true;
            }
            if (response.status != 200 || response.truncated) {
                bool missing = response.status == 404;
                if (response.status == 403 && !response.truncated) {
                    try {
                        const auto document = json::parse(response.body);
                        for (const auto* reason : record_fields(document, "error.errors[].reason", false))
                            if (reason->is_string() && reason->as_string() == "commentsDisabled") missing = true;
                    } catch (const std::exception&) {}
                }
                run.refuse(endpoint.url, missing ? "youtube_comments_unavailable" : "api_page_unavailable",
                           response.truncated ? "response exceeded the byte limit" : "HTTP " + std::to_string(response.status));
                if (missing && replies) {
                    auto& parents = progress.find("parents")->as_array();
                    parents.erase(parents.begin());
                    progress.erase(cursor_field);
                    progress.set(pages_field, progress.integer(pages_field) + 1);
                    save(schedule.front().as_number());
                    continue;
                }
                if (missing) { finished = closed = true; break; }
                save(pacer_.now() + 900);
                return true;
            }
            if (response.body.find(credential->secret) != std::string::npos || utf8_sanitize(response.body) != response.body) {
                run.refuse(endpoint.url, "api_response_refused", "YouTube comment response cannot be retained");
                save(pacer_.now() + 900);
                return true;
            }
        }
        response.url = response.final_url = endpoint.url;
        response.headers.clear();
        response.headers["content-type"] = "application/json";
        YoutubeCommentPage page;
        try { page = youtube_comment_page(json::parse(response.body), recipe, video, visit.str("channel_name"), parent); }
        catch (const std::exception&) {
            run.refuse(endpoint.url, "api_page_unreadable", "YouTube comment response has an invalid shape");
            save(pacer_.now() + 900);
            return true;
        }
        if (!saved) {
            progress.set("body", response.body);
            progress.set("fetched_at", pacer_.now());
            save(schedule.front().as_number());
        }
        const RawBody raw{sha256_hex(response.body), response.content_type(), response.body, spec.record_source};
        size_t offset = static_cast<size_t>(progress.integer("row"));
        const int initial = emitted;
        for (; offset < page.items.size() && emitted < limit; ++offset) {
            if (options_.cancelled && options_.cancelled()) break;
            auto& item = page.items[offset];
            item.fetched_at = progress.find("fetched_at")->as_number();
            const auto key = "youtube_comment:" + item.item_id;
            const auto known = state_.item(spec.watch_id, key);
            Extracted extracted{"", item.published, "", std::move(item.body), "und", "undetermined",
                                std::move(item.links), {}, "youtube_comments"};
            if (emit_extracted(run, site, key, known, true, item.url, "", got, std::move(extracted), raw, "utf-8", &item)) {
                ++emitted;
                if (options_.on_items && options_.stage_items && emitted % 2000 == 0) flush(run);
            }
        }
        if (emitted > initial && !options_.stage_items) {
            std::lock_guard<std::mutex> lock(run.mu);
            run.raw.push_back(raw);
        }
        if (offset < page.items.size()) {
            progress.set("row", offset);
            save(schedule.front().as_number());
            run.count(site, "youtube_comments_pending", static_cast<int>(page.items.size() - offset));
            return false;
        }
        if (page.next == cursor) page.next.clear();
        progress.set(cursor_field, page.next);
        progress.set(pages_field, progress.integer(pages_field) + 1);
        auto& parents = progress.find("parents")->as_array();
        if (replies) {
            if (page.next.empty()) parents.erase(parents.begin());
        } else {
            parents.clear();
            for (const auto& id : page.incomplete_parents) parents.emplace_back(id);
        }
        progress.erase("body");
        progress.erase("fetched_at");
        progress.erase("row");
        save(schedule.front().as_number());
        run.count(site, "youtube_comment_pages");
    }
    if (finished) {
        if (closed) schedule.clear();
        else schedule.erase(schedule.begin());
        progress = json::Value::object();
        if (schedule.empty()) {
            state_.save_youtube_visit(scope, video, -1, "{}");
        } else {
            save(schedule.front().as_number());
        }
        run.count(site, "youtube_comment_visits");
    }
    return true;
}

namespace {

std::string jst_day(const std::string& posted_at) { return posted_at.size() >= 10 ? posted_at.substr(0, 10) : ""; }

json::Value post_author(const std::string& platform, const json::Value& pa, const std::string& posted_at,
                        const std::string& host) {
    json::Value a = json::Value::object();
    if (platform == "forum") {
        const auto id = pa.str("user_id");
        if (!id.empty()) {
            a.set("id", id);
            a.set("scope", host);
        }
        const auto* anonymous = pa.find("anonymous");
        if (!pa.str("name").empty() && !(anonymous && anonymous->as_bool())) a.set("name", pa.str("name"));
        return a;
    }
    if (platform == "ptt") {
        std::string uid = pa.str("user_id");
        if (!uid.empty()) {
            a.set("id", uid);
            a.set("handle", uid);
            a.set("scope", "ptt.cc");
        }
        std::string nick = pa.str("nickname");
        if (!nick.empty()) a.set("name", nick);
        return a;
    }
    bool anonymous = pa.find("anonymous") && pa.find("anonymous")->as_bool();
    std::string name = pa.str("name"), trip = pa.str("trip"), daily = pa.str("daily_id");
    bool cap = pa.find("cap") && pa.find("cap")->as_bool();
    if (!anonymous && !name.empty()) a.set("name", name + (trip.empty() ? "" : " " + trip));
    if (cap) {
        std::string handle = py_strip(replace_all(name, "★", ""));
        if (!handle.empty()) {
            a.set("id", handle);
            a.set("scope", "5ch.io");
        }
    } else if (!trip.empty()) {
        a.set("id", "trip:" + trip);
        a.set("scope", "5ch.io");
    } else if (!daily.empty() && daily != "???" && !jst_day(posted_at).empty()) {
        a.set("id", daily + "@" + jst_day(posted_at));  // a daily ID is a pseudonym for one board-day
        a.set("scope", "5ch.io");
    }
    return a;
}

std::string display_author(const json::Value& post) {
    const json::Value* a = post.find("author");
    if (!a) return "";
    std::string out = a->str("name");
    if (!a->str("trip").empty()) out += " " + a->str("trip");
    if (!a->str("daily_id").empty()) out += " ID:" + a->str("daily_id");
    if (!a->str("user_id").empty() && out.empty()) out = a->str("user_id");
    return py_strip(out);
}

void mark_anonymous_json(std::vector<json::Value>& posts) {
    std::map<std::string, int> counts;
    int named = 0;
    for (const auto& p : posts) {
        const json::Value* a = p.find("author");
        if (!a) continue;
        bool cap = a->find("cap") && a->find("cap")->as_bool();
        if (a->str("trip").empty() && !cap && !a->str("name").empty()) {
            counts[a->str("name")]++;
            named++;
        }
    }
    std::string dominant;
    int best = 0;
    for (const auto& [k, v] : counts)
        if (v > best) { best = v; dominant = k; }
    bool dominant_default = named >= 5 && best * 10 >= named * 3;
    for (auto& p : posts) {
        json::Value* a = p.find("author");
        if (!a) continue;
        std::string name = a->str("name");
        bool cap = a->find("cap") && a->find("cap")->as_bool();
        bool anon = name.find("名無し") != std::string::npos ||
                    (dominant_default && name == dominant && a->str("trip").empty() && !cap);
        if (anon) a->set("anonymous", true);
    }
}

}  // namespace

// A page as text, through the browser when the site asks for that.
std::string Runner::page_html(Run& run, const Site& site, const Response& response, std::string* charset, json::Value* render) {
    auto html = decode_body(response.body, response.header("content-type"), charset, site.extraction.default_encoding);
    if (!site.thread || !renders(site, response)) return html;
    auto page = render_page(run, site, response);
    if (render) *render = std::move(page.evidence);
    return std::move(page.html);
}

struct Runner::ThreadPages {
    json::Value progress = json::Value::object();  // last: the newest page read; next: where to go on
    bool unfinished = false;
    int count = 1;
    std::map<std::string, std::pair<std::string, std::string>> sources;  // post -> its page and that page's digest
};

// A thread's first page is read on every visit. After it, a visit goes on from the last page known,
// so a thread of any length costs a few requests; what a visit has no room for, the next run reads.
Runner::ThreadPages Runner::read_thread_pages(Run& run, const Site& site, const ForumAdapter& forum, const std::string& key,
                                              const std::set<std::string>& stored, const std::string& url,
                                              const std::string& body, const std::string& page, Conversation& c) {
    ThreadPages out;
    if (site.thread->next.empty() && site.thread->pages.empty()) return out;
    const bool newest_first = site.thread->newest_first;
    const auto saved = json::parse(state_.control_get("thread_page:" + run.spec.watch_id, key).value_or("{}"));
    std::set<std::string> have;
    const auto unseen = [&](const std::vector<ForumPost>& posts) {
        return std::any_of(posts.begin(), posts.end(), [&](const auto& p) { return p.key != "0" && !stored.contains(p.key); });
    };
    for (const auto& p : c.posts) have.insert(p.key);
    out.progress = saved;
    std::string current = page, text = body;
    int number = 0;
    std::string next = forum.next_page(text, url, current, number);
    int next_number = 1;
    const auto resume = [&](const char* where, const char* position) {
        if (saved.str(where).empty()) return false;
        next = saved.str(where);
        next_number = static_cast<int>(saved.integer(position));
        return true;
    };
    bool older = false;  // newest first: past the new posts, back where an earlier visit stopped
    if (!newest_first) {
        if (!stored.empty() && !resume("next", "next_number")) resume("last", "last_number");
    } else if (!stored.empty() && !unseen(c.posts)) {
        older = resume("next", "next_number");
        if (!older) next.clear();
    }
    const auto stop_at = [&](const std::string& address, int position) {
        out.unfinished = !address.empty();
        out.progress.set("next", address);
        out.progress.set("next_number", position);
    };
    stop_at("", 0);
    std::set<std::string> visited{current};
    for (int room = forum.pages_per_visit() - 1; !next.empty(); --room) {
        if (!visited.insert(next).second) break;
        if (room <= 0 || (options_.cancelled && options_.cancelled())) { stop_at(next, next_number); break; }
        if (!link_admitted(site, next)) { run.refuse(next, "out_of_scope", "the thread's next page is outside the site"); break; }
        auto got = get(run, site, next, {});
        if (!got.ok) { stop_at(next, next_number); break; }
        const auto& response = got.response;
        if (response.status == 404 || response.status == 410) break;  // past the last page
        if (response.status != 200 || response.truncated) {
            run.refuse(next, "thread_page_unavailable", "HTTP " + std::to_string(response.status));
            stop_at(next, next_number);
            break;
        }
        text = page_html(run, site, response, nullptr, nullptr);
        auto more = forum.read(text, url, site.extraction.timezone, false, &site.media);
        const auto digest = sha256_hex(response.body);
        const bool fresh_page = unseen(more.posts);
        int added = 0;
        for (auto& p : more.posts) {
            if (!have.insert(p.key).second) continue;
            out.sources.emplace(p.key, std::pair{response.final_url, digest});
            c.posts.push_back(std::move(p));
            ++added;
        }
        c.closed |= more.closed;
        run.count(site, "thread_pages");
        ++out.count;
        // The site answers a page past the end with one already read, in place or by a redirect.
        if (!added || (response.final_url != next && visited.contains(response.final_url))) break;
        current = response.final_url;
        number = next_number;
        out.progress.set("last", next);
        out.progress.set("last_number", number);
        next = forum.next_page(text, url, current, number);
        next_number = number + 1;
        if (newest_first && !older && !stored.empty() && !fresh_page) {
            older = resume("next", "next_number");
            if (!older) break;
        }
    }
    return out;
}

void Runner::emit_conversation(Run& run, const Site& site, const ForumAdapter& forum, const std::string& key,
                               const std::optional<SeenItem>& known, bool revisit, const std::string& url,
                               const Response& response, const Got& got, const IndexLink* index, int withheld_through) {
    const Spec& spec = run.spec;
    const ConversationRecipe& recipe = *site.conversation;
    const bool retain_origin = spec.record_source == "ptt" && recipe.retain_origin_evidence &&
                               options_.retain_origin_evidence;
    std::string charset;
    const bool described = site.thread.has_value();
    json::Value rendered;
    std::string html = page_html(run, site, response, &charset, &rendered);
    Conversation c = forum.read(html, url, site.extraction.timezone, retain_origin, &site.media);
    std::string identity = known ? known->item_id : item_identity(spec, key);
    if (described && c.posts.empty() && !(known && known->version)) {
        // A thread nobody has answered, or settings that match nothing. Either way it is looked at
        // again on the site's own schedule, not on every run.
        const double at = pacer_.now();
        state_.transaction([&] {
            state_.save_item(spec.watch_id, key, identity, url, "", "", "no posts", 0, at, !known, revisit);
            state_.save_conversation(spec.watch_id, key, ConversationState{0, 0, at, c.closed});
        });
        run.count(site, "threads_without_posts");
        if (!site.thread->json) run.refuse(url, "thread_has_no_posts", "nothing on the page matched thread.post with an id and a body");
        return;
    }
    if (c.posts.empty() && response.url == forum.read_url(url)) throw ForumError("no posts read");
    const bool fivech = c.platform == "5ch";
    const bool update_projection = fivech && known && state_.control_get("forum_projection", identity) != "1";
    double now = pacer_.now();
    auto conv_state = state_.conversation(spec.watch_id, key);
    // merge: stored posts, then what this read gave (a re-read post replaces its stored form)
    std::map<std::string, json::Value> by_key;
    std::map<std::string, SeenPost> stored;
    std::set<int> previous_numbers;
    std::map<std::string, json::Value> origin_by_post;
    for (const auto& sp : state_.posts_of(identity)) {
        try {
            json::Value v = json::parse(sp.payload);
            std::string k = split(v.str("post_id"), '#').back();
            if (const auto* origin = v.find("ptt_origin"); retain_origin && origin)
                origin_by_post.emplace(v.str("post_id"), *origin);
            v.erase("ptt_origin");
            if (auto* links = v.find("links"); links && links->is_array()) {
                // A numbered tail can reuse posts written before authored URL validation.
                std::erase_if(links->as_array(), [](const auto& link) {
                    return !link.is_string() || !is_authored_http_url(link.as_string());
                });
                if (links->as_array().empty()) v.erase("links");
            }
            by_key[k] = v;
            stored[k] = sp;
            if (fivech && (recipe.post_items == "new" || update_projection)) previous_numbers.insert(sp.n);
        } catch (...) {
        }
    }
    ThreadPages pages;
    if (described) {
        std::set<std::string> stored_keys;
        for (const auto& [k, _] : stored) stored_keys.insert(k);
        pages = read_thread_pages(run, site, forum, key, stored_keys, url, html, response.final_url, c);
        // Numbers are the site's own, or the order in which each post was first read. They never change.
        std::map<std::string, int> numbers;
        int top = 0;
        for (const auto& [k, sp] : stored) { numbers[k] = sp.n; top = std::max(top, sp.n); }
        for (auto& p : c.posts) {
            if (p.key == "0") p.n = 0;
            else if (!site.thread->numbered) {
                const auto held = numbers.find(p.key);
                p.n = held == numbers.end() ? ++top : held->second;
            }
            numbers[p.key] = p.n;
        }
        for (auto& p : c.posts)
            for (const auto& id : p.reply_ids)
                if (const auto to = numbers.find(id); to != numbers.end()) { if (to->second != p.n) p.replies_to.push_back(to->second); }
                else if (site.thread->numbered && id.size() < 8 && std::all_of(id.begin(), id.end(), ::isdigit))
                    p.replies_to.push_back(std::stoi(id));  // the answered post was deleted: the answer still names it
    }
    auto save_pages = [&] {
        if (!described) return;
        state_.control_set("thread_page:" + spec.watch_id, key, json::dump(pages.progress));
        if (pages.unfinished) state_.control_set("thread_more:" + spec.watch_id, key, url);
        else state_.control_erase("thread_more:" + spec.watch_id, key);
    };
    std::map<std::string, std::string> read_digest;
    std::map<std::string, std::string> published_digests;
    std::map<std::string, json::Value> media_by_post;
    bool retry_media = false;
    for (const auto& p : c.posts) {
        auto post = p.to_json(c.platform, c.thread_key);
        if (retain_origin) origin_by_post.erase(post.str("post_id"));
        if (!p.origin_metadata.empty()) {
            const auto id = post.str("post_id");
            json::Value evidence = json::Value::object();
            evidence.set("post_id", id);
            evidence.set("account", p.author.user_id);
            evidence.set("published_at", p.posted_at);
            evidence.set("source_url", c.canonical_url);
            evidence.set("fetched_at", utc_iso(now));
            evidence.set("kind", p.n == 0 ? "article" : "push");
            json::Value lines = json::Value::array();
            for (const auto& line : p.origin_metadata) lines.push(line);
            evidence.set("metadata", std::move(lines));
            origin_by_post.emplace(id, std::move(evidence));
        }
        by_key[p.key] = std::move(post);
        const auto base_digest = media_content_digest(p.digest(), p.media);
        read_digest[p.key] = base_digest;
        if (recipe.post_items == "new" && !p.media.empty()) {
            const auto post_id = identity + (c.platform != "ptt" ? ".p" + p.key :
                                                                       (p.key == "0" ? ".p0" : "." + p.key));
            auto refs = capture_refs(run, site, post_id, base_digest, p.posted_at, p.media);
            if (refs.size()) {
                for (const auto& ref : refs.as_array()) {
                    const auto outcome = ref.str("outcome");
                    retry_media |= outcome == "fetch_failed" || outcome == "store_failed" ||
                                   outcome == "host_refusing" || outcome == "http_429" || starts_with(outcome, "http_5");
                }
                read_digest[p.key] = sha256_hex(base_digest + "\n" + canonical_bytes(refs));
                published_digests.emplace(p.key, base_digest);
                media_by_post.emplace(p.key, std::move(refs));
            } else if (auto prior = stored.find(p.key); prior != stored.end() &&
                       state_.control_get("media_observation", post_id) == base_digest) {
                read_digest[p.key] = prior->second.content_sha256;
            }
        }
    }
    auto append_origin = [&](json::Value& evidence, const json::Value& post) {
        if (auto found = origin_by_post.find(post.str("post_id")); found != origin_by_post.end())
            evidence.push(found->second);
    };
    std::vector<json::Value> posts;
    for (auto& [k, v] : by_key) posts.push_back(v);
    std::stable_sort(posts.begin(), posts.end(), [](const json::Value& a, const json::Value& b) { return a.integer("n") < b.integer("n"); });
    if (fivech) mark_anonymous_json(posts);
    if (posts.empty()) throw ForumError("no posts read");
    const bool has_opening = described ? posts.front().integer("n") <= 1 : !fivech || posts.front().integer("n") == 1;
    const int max_n = static_cast<int>(posts.back().integer("n"));
    const bool contiguous = described ? !pages.unfinished :
        !fivech || (has_opening && posts.size() == static_cast<size_t>(max_n));
    const bool closed = c.closed || (fivech && conv_state && conv_state->closed);
    const bool finish_revisits = closed && contiguous;
    auto first_reply = [](const json::Value& post) -> int {
        const auto* replies = post.find("replies_to");
        return replies && replies->size() ? static_cast<int>(replies->as_array().front().as_int()) : -1;
    };
    std::set<int> repair_posts;
    if (update_projection) {
        const bool repair_root = !previous_numbers.count(1);
        for (const auto& post : posts) {
            const int n = static_cast<int>(post.integer("n"));
            const int parent = first_reply(post);
            if (previous_numbers.count(n) && (repair_root || (recipe.post_items == "new" &&
                    parent >= 1 && !previous_numbers.count(parent))))
                repair_posts.insert(n);
        }
    }
    auto save_projection = [&] {
        if (fivech && (!known || update_projection)) state_.control_set("forum_projection", identity, "1");
    };
    // the conversation digest: every post's digest in order, and the title
    std::string basis = c.title;
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        basis += "\n" + (read_digest.count(k) ? read_digest[k] : stored.count(k) ? stored[k].content_sha256 : "");
    }
    if (pages.unfinished) basis += "\nmore pages to read";
    std::string digest = sha256_hex(basis);
    auto save_media_revision = [&] {
        if (!site.media.capture || !options_.media_admissions || c.platform != "5ch" || response.url != url ||
            retry_media || (options_.cancelled && options_.cancelled())) return;
        auto revision = options_.media_admissions->thread_revision(spec.record_source, identity + ".p");
        if (!revision.empty()) state_.control_set("thread_media_revision", identity, revision);
    };
    if (known && known->content_sha256 == digest && repair_posts.empty()) {
        state_.save_item(spec.watch_id, key, known->item_id, url, "", "", digest, known->version, now, false, revisit);
        if (conv_state && closed != conv_state->closed) {
            conv_state->closed = closed;
            state_.save_conversation(spec.watch_id, key, *conv_state);
        }
        save_projection();
        save_media_revision();
        save_pages();
        if (finish_revisits) state_.finish_revisits(spec.watch_id, key, static_cast<int>(site.revisit_after_seconds.size()));
        std::lock_guard<std::mutex> g(run.mu);
        run.unchanged += 1;
        return;
    }
    int version = known ? known->version + 1 : 1;
    // bound the snapshot: the opener and the newest posts
    int omitted = 0;
    std::vector<json::Value> snapshot = posts;
    if (static_cast<int>(snapshot.size()) > recipe.max_posts) {
        omitted = static_cast<int>(snapshot.size()) - recipe.max_posts;
        std::vector<json::Value> kept{snapshot.front()};
        kept.insert(kept.end(), snapshot.end() - (recipe.max_posts - 1), snapshot.end());
        snapshot = kept;
    }
    const bool complete = omitted == 0 && contiguous;
    const auto [robots, robots_reason] = robots_record(site, got);
    std::string impersonation = transport_.impersonation(spec.impersonation_profile);
    std::string ua = !site.user_agent.empty() ? site.user_agent :
                     impersonation == "none" ? browser_user_agent() : "impersonate:" + impersonation;
    std::string terms_id = got.gate.decision ? got.gate.decision->id : "";
    json::Value prov = provenance(spec, site, &got, ua, robots, terms_id, now);
    json::Value community = json::Value::object();
    community.set("id", site.site_id);
    community.set("name", c.board);
    community.set("kind", "board");
    // conversation block
    json::Value conv = json::Value::object();
    conv.set("conversation_id", identity);
    conv.set("platform", c.platform);
    conv.set("board", c.board);
    conv.set("thread_key", c.thread_key);
    conv.set("canonical_url", c.canonical_url);
    conv.set("title", c.title);
    conv.set("post_count", static_cast<long long>(posts.size()));
    conv.set("complete", complete);
    conv.set("closed", closed);
    if (omitted) conv.set("omitted", omitted);
    json::Value arr = json::Value::array();
    for (const auto& p : snapshot) arr.push(p);
    conv.set("posts", arr);
    std::set<std::string> ids;
    int named = 0;
    for (const auto& p : posts) {
        const json::Value* a = p.find("author");
        if (!a) continue;
        if (!a->str("daily_id").empty()) ids.insert(a->str("daily_id"));
        if (!a->str("user_id").empty()) ids.insert(a->str("user_id"));
        if (!(a->find("anonymous") && a->find("anonymous")->as_bool()) && !a->str("name").empty()) ++named;
    }
    json::Value participants = json::Value::object();
    participants.set("posts", static_cast<long long>(posts.size()));
    participants.set(!fivech ? "distinct_users" : "distinct_daily_ids", static_cast<long long>(ids.size()));
    participants.set("named", named);
    conv.set("participants", participants);
    json::Value growth = json::Value::object();
    int previous_count = conv_state ? conv_state->post_count : 0;
    if (known) growth.set("previous_version", known->version);
    growth.set("previous_post_count", static_cast<long long>(stored.size()));
    int new_from = 0;
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        if (!stored.count(k)) { new_from = static_cast<int>(p.integer("n")); break; }
    }
    if (new_from) growth.set("new_from", new_from);
    growth.set("first_seen_at", utc_iso(conv_state ? conv_state->first_seen : (known ? known->first_seen : now)));
    conv.set("growth", growth);
    if (!c.answers_title.empty()) {
        json::Value ans = json::Value::object();
        ans.set("title", c.answers_title);
        if (!c.quoted_author.empty()) ans.set("quoted_author", c.quoted_author);
        conv.set("answers", ans);
    }
    Conversation for_text = c;
    for_text.posts.clear();
    std::string text;
    for (const auto& p : snapshot) {
        if (!text.empty()) text += "\n\n";
        std::string head = (c.platform == "ptt" ? "#" : ">>") + std::to_string(p.integer("n"));
        if (!p.str("push").empty()) head += " " + p.str("push");
        std::string who = display_author(p);
        if (!who.empty()) head += " " + who;
        if (!p.str("posted_at").empty()) head += " " + p.str("posted_at");
        text += head + "\n" + (p.find("deleted") ? std::string("[deleted]") : p.str("text"));
    }
    Extracted told;
    told.language = site.extraction.language.empty() ? "und" : site.extraction.language;
    told.language_source = site.extraction.language.empty() ? "undetermined" : "declared";
    if (site.extraction.detect_language || options_.detect_language) {
        std::string said;
        for (const auto& p : snapshot) if (!p.find("deleted")) said += p.str("text") + "\n";
        if (const auto why = tell_language(run, site, said, told); !why.empty()) run.refuse(url, "worker_failed", why);
    }
    if (site.selection && !(known && known->version) &&
        !kept_by(*site.selection, bcp47(told.language), c.title + "\n" + text)) {
        // Its posts are not remembered, so a later word that matches brings the whole thread.
        state_.transaction([&] {
            state_.save_item(spec.watch_id, key, identity, url, "", "", digest, 0, now, true, revisit);
            state_.save_conversation(spec.watch_id, key,
                                     ConversationState{max_n, 0, conv_state ? conv_state->first_seen : now, closed});
        });
        run.count(site, "not_kept");
        return;
    }
    const json::Value& opener = posts.front();
    const std::string thread_root = fivech ? c.thread_key + "#1" : opener.str("post_id");
    json::Value item = json::Value::object();
    item.set("schema", item_schema());
    item.set("record_source", spec.record_source);
    item.set("item_id", identity);
    item.set("version", version);
    item.set("url", c.canonical_url);
    item.set("title", c.title);
    item.set("text", text);
    item.set("language", bcp47(told.language));
    const auto published_at = c.published_at.empty() && has_opening ? opener.str("posted_at") : c.published_at;
    item.set("published_at", published_at);
    json::Value thread = json::Value::object();
    if (has_opening) {
        json::Value oa = post_author(c.platform, *opener.find("author"), opener.str("posted_at"), url_host(c.canonical_url));
        if (oa.size()) item.set("author", oa);
        thread.set("post_id", thread_root);
        thread.set("post_kind", "thread_start");
    }
    thread.set("root_id", thread_root);
    item.set("thread", thread);
    item.set("community", community);
    item.set("provenance", prov);
    const auto body_sha = sha256_hex(response.body);
    json::Value provider = http_record(response, charset, body_sha, index);
    auto thread_origin = json::Value::array();
    if (!origin_by_post.empty())
        for (const auto& post : snapshot) append_origin(thread_origin, post);
    if (thread_origin.size()) provider.set("ptt_origin", std::move(thread_origin));
    if (!rendered.is_null()) provider.set("render", rendered);
    if (told.language_check.is_object() && spec.record_source != "ptt") provider.set("language_check", told.language_check);
    if (!pages.sources.empty()) provider.set("pages_read", static_cast<long long>(pages.count));
    item.set("provider_record", std::move(provider));
    json::Value w = json::Value::object();
    w.set("watch_id", spec.watch_id);
    w.set("spec_sha256", spec.digest);
    w.set("site_id", site.site_id);
    w.set("item_kind", site.item_kind);
    w.set("run_id", run.run_id);
    w.set("change", version > 1 ? "changed" : "new");
    w.set("final_url", response.final_url);
    w.set("http_status", response.status);
    w.set("content_type", response.content_type());
    w.set("content_sha256", digest);
    w.set("body_sha256", body_sha);
    w.set("extraction", "conversation");
    w.set("language_source", told.language_source);
    w.set("published_raw", c.published_raw);
    w.set("published_precision", published_at.empty() ? "none" : "second");
    w.set("egress", site.via_tor ? "tor" : run.egress);
    w.set("robots_reason", robots_reason);
    w.set("content_signal", got.robots ? got.robots->rules.content_signal() : "");
    w.set("impersonation", impersonation);
    if (has_opening) {
        if (const auto* authored = opener.find("links")) w.set("links", *authored);
    }
    item.set("watch", w);
    item.set("conversation", conv);
    json::Array out;
    std::vector<std::pair<std::string, SeenPost>> updates;
    // A reply also advances when a newly observed post supplies evidence for it.
    int post_items = 0;
    constexpr size_t max_answered_posts = 8;
    std::map<int, const json::Value*> by_n;
    for (const auto& p : posts) by_n[static_cast<int>(p.integer("n"))] = &p;
    auto gained_answer = [&](const json::Value& post) {
        const auto* replies = post.find("replies_to");
        if (!replies) return false;
        size_t answered = 0;
        for (const auto& ref : replies->as_array()) {
            const int n = static_cast<int>(ref.as_int());
            if (!by_n.count(n)) continue;
            if (answered++ >= max_answered_posts) break;
            if (!previous_numbers.count(n)) return true;
        }
        return false;
    };
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        int n = static_cast<int>(p.integer("n"));
        const bool is_opener = has_opening && n == opener.integer("n");
        std::string pd = read_digest.count(k) ? read_digest[k] : stored[k].content_sha256;
        auto seen = stored.count(k) ? std::optional<SeenPost>(stored[k]) : std::nullopt;
        int pversion = seen ? seen->version : 0;
        const bool emit = recipe.post_items == "new" && (!withheld_through || n > withheld_through) && (!seen || seen->content_sha256 != pd ||
                          repair_posts.count(n) || (fivech && gained_answer(p)));
        std::string pid = identity + (c.platform != "ptt" ? ".p" + k : (k == "0" ? ".p0" : "." + k));
        if (emit) pversion += 1;
        std::string saved_payload;
        if (auto found = origin_by_post.find(p.str("post_id")); found != origin_by_post.end()) {
            auto saved_post = p;
            saved_post.set("ptt_origin", found->second);
            saved_payload = json::dump(saved_post);
        } else {
            saved_payload = json::dump(p);
        }
        updates.emplace_back(k, SeenPost{pid, pd, std::max(pversion, 1), static_cast<int>(p.integer("n")),
                                        std::move(saved_payload)});
        if (!emit) continue;
        json::Value pi = json::Value::object();
        pi.set("schema", item_schema());
        pi.set("record_source", spec.record_source);
        pi.set("item_id", pid);
        pi.set("version", pversion);
        pi.set("url", p.has("url") ? p.str("url") : c.canonical_url + (c.platform == "5ch" ? std::to_string(n) : ""));
        pi.set("title", c.title);
        pi.set("text", p.find("deleted") ? std::string("[deleted]") : p.str("text"));
        pi.set("language", item.str("language"));
        pi.set("published_at", p.str("posted_at"));
        json::Value pa = post_author(c.platform, *p.find("author"), p.str("posted_at"), url_host(c.canonical_url));
        if (pa.size()) pi.set("author", pa);
        json::Value t = json::Value::object();
        t.set("post_id", p.str("post_id"));
        t.set("root_id", thread_root);
        const json::Value* rt = p.find("replies_to");
        const int parent = first_reply(p);
        if (!is_opener && parent >= 0) {
            if (fivech) t.set("parent_id", c.thread_key + "#" + std::to_string(parent));
            else if (auto found = by_n.find(parent); found != by_n.end()) t.set("parent_id", found->second->str("post_id"));
        }
        if (p.has("quoted_id")) t.set("quoted_id", p.str("quoted_id"));
        const char* kind = "reply";
        if (is_opener) kind = "thread_start";
        else if (c.platform == "ptt" || (described && has_opening && opener.integer("n") == 0 && parent < 0)) kind = "comment";
        else if (parent < 0 && p.has("quoted_id")) kind = "quote";
        t.set("post_kind", kind);
        pi.set("thread", t);
        pi.set("community", community);
        pi.set("provenance", prov);
        json::Value prec = json::Value::object();
        prec.set("conversation_item", identity);
        prec.set("post", p);
        if (fivech && p.has("quoted_url")) {
            const auto quoted_thread = forum.thread_url(p.str("quoted_url"));
            if (site.allows(url_host(quoted_thread)))
                prec.set("quoted_thread_item_id", item_identity(spec, page_item_key(spec, site, quoted_thread)));
        }
        auto post_origin = json::Value::array();
        append_origin(post_origin, p);
        json::Value ctx = json::Value::object();
        ctx.set("conversation_id", identity);
        ctx.set("conversation_version", version);
        ctx.set("n", n);
        json::Value replies = json::Value::array();
        json::Value answered = json::Value::array();
        if (rt)
            for (const auto& x : rt->as_array()) {
                replies.push(x);
                int xn = static_cast<int>(x.as_int());
                if (by_n.count(xn) && answered.size() < max_answered_posts) {
                    json::Value a = json::Value::object();
                    a.set("n", xn);
                    if (retain_origin) a.set("post_id", by_n[xn]->str("post_id"));
                    a.set("author", display_author(*by_n[xn]));
                    a.set("text", py_prefix(by_n[xn]->str("text"), 2000));
                    answered.push(a);
                }
            }
        ctx.set("replies_to", replies);
        ctx.set("answered", answered);
        if (has_opening) {
            json::Value opening = json::Value::object();
            opening.set("n", opener.integer("n"));
            if (retain_origin) {
                opening.set("post_id", opener.str("post_id"));
                opening.set("author", display_author(opener));
            }
            opening.set("title", c.title);
            opening.set("text", py_prefix(opener.str("text"), 2000));
            ctx.set("opening", opening);
        }
        pi.set("context", ctx);
        if (const auto* counts = p.find("counts")) {
            json::Value engagement = json::Value::object();
            for (const char* name : {"likes", "shares", "replies", "quotes", "views"})
                if (const auto* value = counts->find(name)) engagement.set(name, *value);
            if (engagement.size()) {
                engagement.set("captured_at", utc_iso(now));
                pi.set("engagement", std::move(engagement));
            }
        }
        if (p.str("post_id") != opener.str("post_id")) append_origin(post_origin, opener);
        if (post_origin.size()) {
            prec.set("ptt_origin", std::move(post_origin));
            auto body = json::Value::object();
            body.set("sha256", body_sha);
            body.set("bytes", static_cast<long long>(response.body.size()));
            prec.set("raw", std::move(body));
        }
        pi.set("provider_record", std::move(prec));
        json::Value pw = w;
        pw.set("item_kind", "forum_post");
        if (const auto source = pages.sources.find(k); source != pages.sources.end()) {
            pw.set("final_url", source->second.first);
            pw.set("body_sha256", source->second.second);
        }
        pw.set("change", seen ? "changed" : "new");
        pw.set("watch_item_id", identity);
        const auto base_digest = published_digests.find(k);
        pw.set("content_sha256", base_digest == published_digests.end() ? pd : base_digest->second);
        pw.erase("links");
        if (const auto* authored = p.find("links")) pw.set("links", *authored);
        pi.set("watch", pw);
        if (auto media = media_by_post.find(k); media != media_by_post.end())
            pi.set("media_refs", std::move(media->second));
        out.push_back(std::move(pi));
        ++post_items;
    }
    ConversationState cs;
    cs.post_count = max_n;
    cs.last_version = version;
    cs.first_seen = conv_state ? conv_state->first_seen : now;
    cs.closed = closed;
    RawBody raw{body_sha, response.content_type(), response.body, spec.record_source};
    state_.transaction([&] {
        if (options_.stage_items) options_.stage_items(item, out, raw);
        for (const auto& [post_key, post] : updates) {
            if (auto captured = published_digests.find(post_key); captured != published_digests.end())
                state_.control_set("media_observation", post.item_id, captured->second);
            state_.save_post(identity, post_key, post, now);
        }
        state_.save_item(spec.watch_id, key, identity, url, "", "", digest, version, now, true, revisit);
        state_.save_conversation(spec.watch_id, key, cs);
        save_projection();
        save_media_revision();
        save_pages();
        if (finish_revisits) state_.finish_revisits(spec.watch_id, key, static_cast<int>(site.revisit_after_seconds.size()));
    });
    (void)previous_count;
    std::lock_guard<std::mutex> g(run.mu);
    run.items.push_back(std::move(item));
    for (auto& o : out) run.items.push_back(std::move(o));
    if (!options_.stage_items) run.raw.push_back(std::move(raw));
    run.sites[site.site_id][version == 1 ? "new" : "changed"] += 1;
    run.sites[site.site_id]["post_items"] += post_items;
    run.conversations["conversations"] += 1;
    run.conversations["posts_read"] += static_cast<int>(c.posts.size());
    run.conversations["post_items"] += post_items;
}

// ── a run ──

void Runner::tally(Run& run, const std::vector<json::Value>& items) {
    for (const auto& it : items) {
        if (it.has("context")) continue;  // post items are counted apart (native.post_items)
        const json::Value* w = it.find("watch");
        if (!w) continue;
        (w->str("change") == "new" ? run.emitted_new : run.emitted_changed) += 1;
        run.newest = std::max(run.newest, it.str("published_at"));
    }
}

void Runner::flush(Run& run) {
    std::lock_guard<std::mutex> serial(run.flush_mu);
    std::vector<json::Value> items;
    std::vector<RawBody> raw;
    {
        std::lock_guard<std::mutex> g(run.mu);
        items.swap(run.items);
        raw.swap(run.raw);
        tally(run, items);
    }
    if (run.log) run.log->kept(items);
    if (!items.empty() || !raw.empty()) {
        try {
            options_.on_items(std::move(items), std::move(raw));
        } catch (const std::exception& e) {
            run.refuse(run.spec.sites.front().seeds.front().url, "sink_failed", e.what());
        }
    }
    malloc_trim(0);  // give a site's worth back to the system, which may have little
}

json::Value Runner::ground_site(Run& run, const Site& site, const std::string& trigger) {
    const auto& fallback = *site.grounding;
    auto report = json::Value::object();
    report.set("site_id", site.site_id);
    report.set("query", fallback.query);
    report.set("trigger", trigger);
    report.set("leads", 0);
    report.set("hosts", json::Value::array());
    report.set("pages", 0);
    report.set("refused", "");
    auto refuse = [&](const char* reason, const char* detail) {
        run.refuse(site.seeds.front().url, reason, detail);
        report.set("refused", reason);
        return report;
    };

    if (!searchable()) return refuse("grounding_unavailable", "no grounded search on this node");
    if (options_.request_time && options_.request_time() < 0.001) return refuse("grounding_deferred", "acquisition budget exhausted");
    const auto answer = ask_search(run, fallback.query, "", fallback.results);
    if (answer.refused == "search_limit") return refuse("search_limit", answer.detail.c_str());
    if (!answer.answered) {
        if (options_.cancelled && options_.cancelled())
            return refuse("grounding_deferred", "acquisition cancelled or expired");
        return refuse("grounding_failed", options_.search ? answer.detail.c_str() : "grounded search did not return leads");
    }
    if (!answer.well_formed) return refuse("grounding_failed", "invalid grounded search response");

    // Only independently approved public sources enter the citation reader.
    Site cited;
    cited.via_tor = site.via_tor;
    cited.tor = site.tor;
    cited.user_agent = site.user_agent;
    cited.site_id = site.site_id + ".grounded";
    cited.extraction.timezone = site.extraction.timezone;
    cited.item_kind = site.item_kind;
    std::vector<std::tuple<std::string, std::string, std::string>> pages;
    std::set<std::string> seen;
    report.set("leads", answer.hits.size());
    for (const auto& lead : answer.hits) {
        if (pages.size() >= static_cast<size_t>(fallback.max_pages)) break;
        const auto& citation = lead.url;
        const auto host = public_http_host(citation);
        if (host.empty() || owns_host(site, host)) continue;
        const auto url = url_defrag(citation);
        if (!seen.insert(canonical_url(url)).second) continue;
        const auto gate = decisions_.gate(run.spec.record_source, host);
        if (!gate.ok) {
            run.refuse(url, gate.code, gate.detail);
            continue;
        }
        if (!cited.allows(host)) {
            if (cited.hosts.size() >= static_cast<size_t>(fallback.max_hosts)) continue;
            cited.hosts.push_back(host);
        }
        pages.emplace_back(url, py_prefix(lead.title, 1024), lead.provider);
    }
    auto hosts = json::Value::array();
    for (const auto& host : cited.hosts) hosts.push(host);
    report.set("hosts", std::move(hosts));
    int read = 0;
    for (const auto& [url, title, provider] : pages) {
        if (options_.cancelled && options_.cancelled()) break;
        const auto key = site.site_id + ":grounded:" + canonical_url(url);
        auto known = state_.item(run.spec.watch_id, key);
        Headers headers;
        if (known) {
            if (!known->etag.empty()) headers.emplace_back("If-None-Match", known->etag);
            if (!known->last_modified.empty()) headers.emplace_back("If-Modified-Since", known->last_modified);
        }
        auto got = get(run, cited, url, headers, true);
        if (!got.ok) continue;
        ++read;
        if (got.response.status == 304 && known) {
            state_.touch_item(run.spec.watch_id, key, pacer_.now(), false);
            ++run.unchanged;
        } else if (got.response.status != 200 || got.response.truncated) {
            run.refuse(url, "item_unavailable", got.response.truncated ? "citation exceeded the byte limit" :
                       "HTTP " + std::to_string(got.response.status));
        } else {
            GroundedPage origin{site.site_id, fallback.query, url, provider};
            try {
                emit_page(run, cited, key, known, false, url, title, got.response, got, nullptr, &origin);
            } catch (const std::exception& e) {
                run.refuse(url, "extraction_failed", e.what());
            }
        }
    }
    report.set("pages", read);
    return report;
}

CaptureResult Runner::capture(const Spec& spec, const std::string& run_id, const Headers& validators) {
    if (!options_.response_only || spec.sites.size() != 1 || spec.sites.front().seeds.size() != 1 ||
        !spec.sites.front().cookies.empty()) throw std::runtime_error("invalid original response capture");
    const auto& site = spec.sites.front();
    const auto& url = site.seeds.front().url;
    Run run(spec);
    run.run_id = run_id;
    auto got = get_origin(run, site, url, validators, false, nullptr, 0, nullptr);
    if (got.ok && (got.response.truncated || got.response.final_url != url ||
                   got.response.status < 200 || got.response.status > 599)) {
        run.refuse(url, "original_response_unavailable", "HTTP response exceeds bounds or differs from the requested hop");
        got.ok = false;
    }

    auto receipt = json::Value::object();
    receipt.set("schema", "ghimera.capture-run/1");
    receipt.set("run_id", run_id);
    receipt.set("spec_sha256", spec.digest);
    receipt.set("record_source", spec.record_source);
    auto hosts = json::Value::array();
    for (auto& [name, report] : run.hosts) hosts.push(std::move(report));
    receipt.set("hosts", std::move(hosts));
    receipt.set("refusals", json::Value(std::move(run.refusals)));
    std::optional<Response> response;
    if (got.ok && !(options_.cancelled && options_.cancelled())) response = std::move(got.response);
    return {std::move(receipt), std::move(response)};
}

RunResult Runner::read(const Spec& spec, const std::string& run_id, const Response& response) {
    Run run(spec);
    run.run_id = run_id;
    run.egress = options_.egress;
    const auto& site = spec.sites.at(0);
    const auto& url = site.seeds.at(0).url;
    Got got;
    got.ok = true;
    got.response = response;
    try {
        emit_page(run, site, page_item_key(spec, site, url), std::nullopt, false, url, "", response, got);
    } catch (const std::exception& e) {
        run.refuse(url, "extraction_failed", e.what());
    }
    auto receipt = json::Value::object();
    receipt.set("refusals", json::Value(std::move(run.refusals)));
    return {std::move(receipt), std::move(run.items), std::move(run.raw)};
}

RunResult Runner::run(const Spec& spec, const std::string& run_id) {
    double started = pacer_.now();
    Run run(spec);
    run.run_id = run_id;
    run.egress = options_.egress;
    if (options_.records) run.log = std::make_unique<RunLog>(*options_.records, spec, run_id, options_.egress, state_);
    run.browser_log = run.log ? run.log.get() : options_.browser_log;
    const auto count = spec.sites.size();
    const auto cancelled = [&] { return options_.cancelled && options_.cancelled(); };
    auto workers_do = [&](const auto& worker) {
        const auto workers = std::min<size_t>(count, static_cast<size_t>(std::max(1, options_.site_workers)));
        std::vector<std::thread> threads;
        for (size_t k = 0; k < workers; ++k) threads.emplace_back(worker);
        for (auto& t : threads) t.join();
    };
    auto visit_site = [&](const Site& selected, const auto& visit, bool delivers) {
        try { visit(selected); }
        catch (const std::exception& e) { run.refuse(selected.seeds.front().url, "site_failed", e.what()); }
        if (delivers && options_.on_items) flush(run);
        if (run.log) run.log->end_site(selected.site_id);
    };
    const auto collect = [&](const Site& selected) {
        site(run, selected);
        read_elsewhere(run, selected);
    };
    if (run.discovery.limit && count) {
        run.publisher_delivery_deferred = !cancelled() && options_.article_delivery_room && options_.article_delivery_room() <= 0;
        auto locate = [&](const std::string& id) {
            auto found = std::find_if(spec.sites.begin(), spec.sites.end(), [&](const Site& one) { return one.site_id == id; });
            return found == spec.sites.end() ? size_t{0} : static_cast<size_t>(found - spec.sites.begin());
        };
        auto run_phase = [&](Run::PublisherPhase& phase, const auto& visit, bool delivers) {
            const auto cursor = std::string(phase.kind) + "_next";
            bool resumed = false;
            if (options_.resumable_run) {
                auto saved = state_.control_get(phase.kind, spec.watch_id);
                if (saved) {
                    auto checkpoint = json::parse(*saved);
                    resumed = checkpoint.str("run_id") == run_id;
                    if (resumed) {
                        const auto used = checkpoint.integer("used", -1);
                        auto* finished = checkpoint.find("finished");
                        auto* deferred = checkpoint.find("deferred");
                        if (used < 0 || used > phase.limit || !finished || !finished->is_bool() || !deferred || !deferred->is_bool())
                            throw std::runtime_error("invalid saved publisher run budget");
                        phase.used.store(static_cast<int>(used));
                        phase.first_site = checkpoint.str("first_site");
                        phase.last_site = checkpoint.str("last_site");
                        phase.finished = finished->as_bool();
                        phase.deferred = deferred->as_bool();
                    }
                }
            }
            if (phase.finished || cancelled() || run.publisher_delivery_deferred) return;
            const size_t start = locate(resumed ? phase.first_site : state_.control_get(cursor, spec.watch_id).value_or(""));
            phase.first_site = spec.sites[start].site_id;
            size_t claimed = 0;
            std::optional<size_t> first_short;
            std::condition_variable available;
            const auto waiting = [&]() -> const Site& { return spec.sites[(start + claimed) % count]; };
            const auto maximum = [&](const Site& selected) {
                return delivers ? selected.max_items_per_run : selected.max_pages_per_run + selected.backfill_pages_per_run;
            };
            const auto room = [&] { return phase.limit - phase.used.load() - phase.promised; };
            workers_do([&] {
                for (;;) {
                    std::unique_lock<std::mutex> lock(phase.mu);
                    const auto stopped = [&] { return cancelled() || claimed == count || phase.capped(); };
                    // Dispatch in site order. A later, faster worker cannot spend an earlier site's allowance.
                    available.wait(lock, [&] { return stopped() || room() >= maximum(waiting()) || phase.promised == 0; });
                    if (stopped()) return;
                    const auto& selected = waiting();
                    const auto ordinal = claimed++;
                    const auto promised = std::min(room(), maximum(selected));
                    phase.allowance.emplace(selected.site_id, promised);
                    phase.promised += promised;
                    lock.unlock();
                    visit_site(selected, visit, delivers);
                    lock.lock();
                    const auto unused = phase.allowance.at(selected.site_id);
                    if (!unused && promised < maximum(selected) && (!first_short || ordinal < *first_short))
                        first_short = ordinal;
                    phase.promised -= unused;
                    phase.allowance.erase(selected.site_id);
                    lock.unlock();
                    available.notify_all();
                }
            });
            if (cancelled()) return;
            size_t next = claimed;
            if (next == count && first_short) next = *first_short;
            phase.deferred |= phase.capped() && next < count;
            if (resumed && !claimed && phase.capped() && !phase.last_site.empty()) {
                const auto position = (locate(phase.last_site) + 1) % count;
                next = (position + count - start) % count;
            }
            phase.finished = true;
            if (phase.deferred || options_.resumable_run) state_.transaction([&] {
                if (phase.deferred) state_.control_set(cursor, spec.watch_id, spec.sites[(start + next) % count].site_id);
                if (options_.resumable_run)
                    state_.control_set(phase.kind, spec.watch_id, json::dump(phase.checkpoint(run_id, phase.used.load())));
            });
        };
        run_phase(run.discovery, [&](const Site& selected) { discover_publisher_site(run, selected); }, false);
        run_phase(run.articles, collect, true);
    } else {
        std::atomic<size_t> next{0};
        workers_do([&] {
            while (!cancelled()) {
                const auto i = next++;
                if (i >= count) break;
                visit_site(spec.sites[i], collect, true);
            }
        });
    }
    if (spec.record_source == "youtube") {
        emit_youtube_comments(run);
        if (options_.on_items) flush(run);
    }
    auto grounded = json::Value::array();
    const auto primary_refusals = run.refusals.size();
    for (const auto& s : spec.sites) {
        if (options_.cancelled && options_.cancelled()) break;
        if (!s.grounding) continue;
        const auto trigger = grounding_trigger(s, std::span(run.refusals).first(primary_refusals));
        if (trigger.empty()) continue;
        grounded.push(ground_site(run, s, trigger));
        if (options_.on_items) flush(run);
    }
    RunResult result;
    json::Value r = json::Value::object();
    r.set("schema", "ghimera.watch-run/1");
    r.set("run_id", run_id);
    r.set("watch_id", spec.watch_id);
    r.set("spec_sha256", spec.digest);
    r.set("record_source", spec.record_source);
    r.set("egress", options_.egress);
    r.set("started_at", utc_iso(started));
    r.set("finished_at", utc_iso(pacer_.now()));
    r.set("list_pages", run.list_pages);
    r.set("candidates", run.candidates);
    r.set("skipped_known", run.skipped_known);
    tally(run, run.items);
    r.set("items_new", run.emitted_new);
    r.set("items_changed", run.emitted_changed);
    r.set("items_unchanged", run.unchanged);
    r.set("newest_published_at", run.newest);
    if (run.discovery.limit) {
        auto budget = json::Value::object();
        budget.set("discovery_requests", run.discovery.used.load());
        budget.set("article_requests", run.articles.used.load());
        budget.set("max_discovery_requests", run.discovery.limit);
        budget.set("max_articles", run.articles.limit);
        budget.set("discovery_deferred", run.discovery.deferred);
        budget.set("articles_deferred", run.articles.deferred);
        budget.set("delivery_deferred", run.publisher_delivery_deferred);
        r.set("publisher_budget", std::move(budget));
    }
    json::Value sites = json::Value::object();
    for (const auto& [sid, counts] : run.sites) {
        json::Value c = json::Value::object();
        for (const auto& [k, v] : counts) c.set(k, v);
        sites.set(sid, c);
    }
    r.set("sites", sites);
    if (run.ranked_charts.size()) r.set("ranked_charts", std::move(run.ranked_charts));
    auto worker_calls = json::Value::object();
    for (const auto& [op, calls] : run.worker_calls) {
        auto counters = json::Value::object();
        counters.set("answered", calls.answered);
        counters.set("failed", calls.failed);
        counters.set("wait_seconds", calls.wait_seconds);
        counters.set("occupied_seconds", calls.occupied_seconds);
        worker_calls.set(op, std::move(counters));
    }
    r.set("worker_calls", std::move(worker_calls));
    if (options_.search)
        if (auto searches = options_.search->receipt(state_, run.search_use, pacer_.now()); searches.size()) r.set("searches", std::move(searches));
    json::Value hosts = json::Value::array();
    for (const auto& [h, v] : run.hosts) hosts.push(v);
    r.set("hosts", hosts);
    json::Value refusals = json::Value::array();
    for (const auto& x : run.refusals) refusals.push(x);
    r.set("refusals", refusals);
    if (!run.media_pending.empty()) r.set("media_pending", std::move(run.media_pending));
    if (grounded.size()) r.set("grounded", std::move(grounded));
    if (decisions_.robots() && options_.allow_robots_override) {
        r.set("robots_decision", decisions_.robots()->decision_id);
        json::Value o = json::Value::object();
        for (const auto& [h, n] : run.overridden) o.set(h, n);
        r.set("robots_overridden", o);
    }
    json::Value native = json::Value::object();
    native.set("collector", kCollector);
    native.set("version", kVersion);
    native.set("impersonation", transport_.impersonation(spec.impersonation_profile));
    native.set("post_items", static_cast<long long>(run.conversations["post_items"]));
    native.set("conversations", static_cast<long long>(run.conversations["conversations"]));
    native.set("posts_read", static_cast<long long>(run.conversations["posts_read"]));
    r.set("native", native);
    if (run.log) {
        run.log->kept(run.items);
        r.set("run_log", run.log->finish(cancelled(), pacer_.now() - started));
    }
    result.receipt = r;
    result.items = std::move(run.items);
    result.raw = std::move(run.raw);
    return result;
}

}  // namespace ghn
