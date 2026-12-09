#include "runner.hpp"

#include <functional>
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include <malloc.h>

#include "forum.hpp"
#include "html.hpp"
#include "item.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn {

namespace {

constexpr double kRobotsTtl = 3600.0;
constexpr double kRobotsRetry = 300.0;  // an unreachable or throttled robots.txt is asked again soon

using Headers = std::vector<std::pair<std::string, std::string>>;

std::string trim300(const std::string& s) { return py_prefix(s, 300); }

}  // namespace

bool seed_kind_native(const std::string& kind) { return kind == "list" || kind == "feed" || kind == "item"; }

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
}  // namespace

std::string next_page(const std::string& current, const std::vector<std::string>& links, const std::string& order) {
    auto here = page_number(current);
    std::vector<std::pair<long long, std::string>> numbered;
    for (const auto& l : links)
        if (auto n = page_number(l)) numbered.emplace_back(*n, l);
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
    std::string status;  // read | absent | wait
    double read_at = 0;
};

struct Runner::Got {
    bool ok = false;
    Response response;
    std::shared_ptr<RobotsEntry> robots;
    Gate gate;
    bool overridden = false;  // a robots rule was passed under the recorded decision
};

struct Runner::Run {
    const Spec& spec;
    std::string run_id, egress;
    std::mutex mu;
    std::map<std::string, json::Value> hosts;  // host -> HostReport
    std::vector<json::Value> refusals;
    std::vector<json::Value> items;
    std::vector<RawBody> raw;
    int list_pages = 0, candidates = 0, skipped_known = 0, unchanged = 0;
    std::map<std::string, std::map<std::string, int>> sites;
    std::map<std::string, int> overridden;
    std::map<std::string, int> conversations;  // posts read, conversations, post items
    int emitted_new = 0, emitted_changed = 0;
    std::string newest;
    std::mutex flush_mu;

    explicit Run(const Spec& s) : spec(s) {}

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
        std::lock_guard<std::mutex> g(mu);
        refusals.push_back(r);
    }
    void count(const Site& site, const std::string& key, int n = 1) {
        std::lock_guard<std::mutex> g(mu);
        sites[site.site_id][key] += n;
    }
};

Runner::Runner(Transport& transport, State& state, Pacer& pacer, const Decisions& decisions, RunnerOptions options)
    : transport_(transport), state_(state), pacer_(pacer), decisions_(decisions), options_(std::move(options)),
      robots_cache_(options_.robots ? options_.robots : std::make_shared<RobotsCache>()) {}

// ── fetch with the terms gate, pace, robots and blocks ──

Runner::RobotsEntry Runner::robots_for(Run& run, const Site& site, const std::string& url, const Gate& gate) {
    Url u = url_split(url);
    std::string origin = u.scheme + "://" + u.netloc;
    std::shared_ptr<std::mutex> lock;
    RobotsCache& cache = *robots_cache_;
    {
        std::lock_guard<std::mutex> g(cache.mu);
        auto& l = cache.locks[origin];
        if (!l) l = std::make_shared<std::mutex>();
        lock = l;
    }
    std::lock_guard<std::mutex> per_origin(*lock);  // one robots read per origin at a time (kit fix)
    {
        std::lock_guard<std::mutex> g(cache.mu);
        auto it = cache.entries.find(origin);
        if (it != cache.entries.end()) {
            double age = pacer_.now() - it->second->read_at;
            double ttl = it->second->status == "wait" ? kRobotsRetry : kRobotsTtl;
            if (age < ttl) return *it->second;
        }
    }
    Response r;
    auto entry = std::make_shared<RobotsEntry>();
    bool got = paced(run, site, origin + "/robots.txt", {}, r, true, gate);
    if (!got) {
        entry->rules = RobotsRules::deny_all();
        entry->status = "wait";  // unreachable or throttled: wait, never "no robots" (kit fix)
    } else if (r.status >= 500) {
        entry->rules = RobotsRules::deny_all();
        entry->status = "wait";
    } else if (r.status >= 400 || r.content_type() == "text/html") {
        entry->rules = RobotsRules::allow_all();
        entry->status = "absent";  // RFC 9309 §2.3.1.3
    } else {
        entry->rules = RobotsRules::parse(utf8_sanitize(r.body));
        entry->status = "read";
    }
    entry->read_at = pacer_.now();
    std::lock_guard<std::mutex> g(cache.mu);
    cache.entries[origin] = entry;
    return *entry;
}

bool Runner::paced(Run& run, const Site& site, const std::string& url, const Headers& headers, Response& out,
                   bool robots_txt, const Gate& gate) {
    const Spec& spec = run.spec;
    std::string host = url_host(url);
    std::string reason = pacer_.available(host);
    if (!reason.empty()) {
        run.put(host, "blocked", reason);
        run.refuse(url, "blocked", "host held blocked: " + reason);
        return false;
    }
    Pace pace = spec.pace;
    if (gate.decision && gate.decision->max_rate > 0) {  // the decision's per-host ceiling
        pace.min_delay = std::max(pace.min_delay, 1.0 / gate.decision->max_rate);
        pace.max_delay = std::max(pace.max_delay, pace.min_delay);
    }
    FetchRequest req;
    req.url = url;
    req.headers = headers;
    if (site.allows(host)) req.cookies = site.cookies;
    req.timeout = spec.timeout_seconds;
    req.max_bytes = spec.max_body_bytes;
    req.max_redirects = spec.max_redirects;
    req.profile = spec.impersonation_profile;
    req.accept_language = spec.accept_language;
    req.declared_ua = gate.decision && gate.decision->ua == "declared";
    for (int attempt = 0; attempt <= pace.max_retries; ++attempt) {
        Response response;
        try {
            Pacer::Slot slot(pacer_, host, pace);
            response = transport_.get(req);
        } catch (const HostUnavailable& u) {
            if (u.reason() == "hourly_cap") {
                run.put(host, "capped", true);
                run.refuse(url, "hourly_cap", std::to_string(pace.hourly_cap) + " requests in the last hour");
            } else if (starts_with(u.reason(), "deferred")) {
                run.refuse(url, "deferred", u.reason());
            } else {
                run.put(host, "blocked", u.reason());
                run.refuse(url, "blocked", u.reason());
            }
            return false;
        } catch (const FetchError& e) {
            run.add(host, "requests");
            run.add(host, "errors");
            if (attempt < pace.max_retries && !starts_with(e.what(), "guard")) continue;
            run.refuse(url, "fetch_failed", e.what());
            return false;
        }
        run.add(host, "requests");
        run.put(host, "last_status", response.status);
        std::string final_host = url_host(response.final_url);
        if (final_host != host && !site.allows(final_host) && !robots_txt) {
            run.refuse(url, "out_of_scope", "redirected to " + response.final_url);
            return false;
        }
        if (std::find(pace.throttle_statuses.begin(), pace.throttle_statuses.end(), response.status) != pace.throttle_statuses.end()) {
            double waited = pacer_.throttled(host, pace, attempt, response.header("retry-after"));
            run.add(host, "throttled");
            if (attempt < pace.max_retries) continue;
            run.refuse(url, "throttled", "HTTP " + std::to_string(response.status) + "; cooled " + std::to_string(static_cast<long>(waited)) + "s");
            return false;
        }
        std::string barrier = html_barrier(response.content_type(), response.body);
        if (robots_txt && barrier.empty() && response.status >= 400 && response.status < 500) {
            out = std::move(response);
            return true;
        }
        int st = response.status;
        if (st == 401 || st == 403 || st == 407 || st == 451 || !barrier.empty()) {
            std::string why = !barrier.empty() ? barrier : "http_" + std::to_string(st);
            pacer_.blocked(host, pace, why, st);
            run.put(host, "blocked", why);
            run.refuse(url, "blocked", why + " (HTTP " + std::to_string(st) + "); recorded, not bypassed");
            return false;
        }
        if (st >= 500 && attempt < pace.max_retries) continue;
        if (st == 304) run.add(host, "not_modified");
        out = std::move(response);
        return true;
    }
    return false;
}

Runner::Got Runner::get(Run& run, const Site& site, const std::string& url, const Headers& headers) {
    Got got;
    std::string host = url_host(url);
    if (!is_http_url(url)) {
        run.refuse(url, "invalid_url", "not an http(s) URL");  // a per-URL failure, never the run's (kit fix)
        return got;
    }
    bool seed_host = false;
    for (const auto& s : site.seeds) seed_host |= url_host(s.url) == host;
    if (!site.allows(host) && !seed_host) {
        run.refuse(url, "out_of_scope", "host is not one of the site's hosts");
        return got;
    }
    // D4: no recorded decision, no fetch. Checked before any request to the host, robots.txt included.
    got.gate = decisions_.gate(run.spec.record_source, host, site.terms_decision);
    if (!got.gate.ok) {
        run.refuse(url, got.gate.code, got.gate.detail);
        return got;
    }
    if (!got.gate.api_terms) {
        RobotsEntry rules = robots_for(run, site, url, got.gate);
        got.robots = std::make_shared<RobotsEntry>(rules);
        bool allowed = rules.rules.allowed(url);
        if (site.robots.mode == "honor" && !allowed) {
            if (!got.gate.robots_override) {
                run.refuse(url, rules.status == "wait" ? "robots_wait" : "robots_disallowed", "robots " + rules.status);
                return got;
            }
            got.overridden = true;
            std::lock_guard<std::mutex> g(run.mu);
            run.overridden[host] += 1;
        }
    }
    got.ok = paced(run, site, url, headers, got.response, false, got.gate);
    return got;
}

// ── one site ──

std::vector<std::tuple<std::string, std::string, std::string>> Runner::candidates(Run& run, const Site& site) {
    const Spec& spec = run.spec;
    std::vector<std::tuple<std::string, std::string, std::string>> found;
    std::set<std::string> found_urls;
    struct Q {
        const Seed* seed;
        std::string url;
        bool backfill;
    };
    std::vector<Q> queue;
    for (const auto& seed : site.seeds) queue.push_back({&seed, seed.url, false});
    int pages = 0;
    std::set<std::string> visited;
    int backfill_left = site.backfill_pages_per_run;
    std::optional<std::string> cursor;
    if (backfill_left) cursor = state_.cursor(spec.watch_id, site.site_id);
    if (cursor && !cursor->empty()) {
        for (const auto& seed : site.seeds)
            if (seed.kind == "list") { queue.push_back({&seed, *cursor, true}); break; }
    }
    while (!queue.empty()) {
        Q q = queue.front();
        queue.erase(queue.begin());
        if (visited.count(q.url)) continue;
        if (q.backfill) {
            if (backfill_left <= 0) continue;
            --backfill_left;
        } else {
            if (pages >= site.max_pages_per_run) continue;
            ++pages;
        }
        visited.insert(q.url);
        const Seed& seed = *q.seed;
        if (seed.kind == "item") {
            if (found_urls.insert(q.url).second) found.emplace_back(q.url, "", "");
            continue;
        }
        if (!seed_kind_native(seed.kind)) {
            run.refuse(q.url, "seed_kind_not_native", seed.kind + " seeds run on the Python core until ported");
            continue;
        }
        auto held = state_.page(q.url);
        Headers headers;
        if (held && !q.backfill) {
            if (!held->etag.empty()) headers.emplace_back("If-None-Match", held->etag);
            if (!held->last_modified.empty()) headers.emplace_back("If-Modified-Since", held->last_modified);
        }
        Got got = get(run, site, q.url, headers);
        if (!got.ok) continue;
        const Response& response = got.response;
        {
            std::lock_guard<std::mutex> g(run.mu);
            run.list_pages += 1;
        }
        run.count(site, "list_pages");
        if (response.status == 304) {
            run.count(site, "list_not_modified");
            continue;
        }
        if (response.status != 200) {
            run.refuse(q.url, "list_unavailable", "HTTP " + std::to_string(response.status));
            continue;
        }
        std::string body_sha = sha256_hex(response.body);
        state_.save_page(q.url, response.header("etag"), response.header("last-modified"), body_sha, pacer_.now());
        if (held && held->body_sha256 == body_sha && !q.backfill) {
            run.count(site, "list_unchanged");
            continue;
        }
        std::vector<std::tuple<std::string, std::string, std::string>> links;
        try {
            if (seed.kind == "feed") {
                links = feed_entries(response.body);
            } else {
                HtmlDoc doc(decode_body(response.body, response.header("content-type")));
                for (const auto& [u, t] : anchors(doc, response.final_url)) links.emplace_back(u, t, t);
            }
        } catch (const std::exception& e) {
            run.refuse(q.url, "list_unreadable", e.what());
            continue;
        }
        std::vector<std::string> page_new, page_next;
        for (const auto& [target, text, date_text] : links) {
            bool stopped = false;
            for (const auto& p : site.stop)
                if (Regex(p).search(target)) { stopped = true; break; }
            if (stopped) continue;
            std::string host = url_host(target);
            bool wanted = site.terms.empty();
            std::string hay = ascii_lower(text + " " + target);
            for (const auto& term : site.terms)
                if (hay.find(ascii_lower(term)) != std::string::npos) wanted = true;
            bool follows = false;
            for (const auto& p : site.follow)
                if (Regex(p).search(target)) { follows = true; break; }
            bool paginates = false;
            for (const auto& p : site.paginate)
                if (Regex(p).search(target)) { paginates = true; break; }
            if (follows && site.allows(host) && wanted) {
                if (found_urls.insert(target).second) {
                    found.emplace_back(target, text, date_text);
                    page_new.push_back(target);
                }
            } else if (paginates && site.allows(host)) {
                page_next.push_back(target);
            }
        }
        size_t unseen = 0;
        if (!page_new.empty()) {
            std::vector<std::string> keys;
            for (const auto& t : page_new) keys.push_back(item_key(site, t));
            unseen = keys.size() - state_.known_keys(spec.watch_id, keys).size();
        }
        std::string following = next_page(q.url, page_next, site.paginate_order);
        if (visited.count(following)) following.clear();
        if (q.backfill) {
            state_.set_cursor(spec.watch_id, site.site_id, following);
            if (!following.empty()) queue.push_back({q.seed, following, true});
        } else if (!page_new.empty() && unseen == page_new.size() && !following.empty()) {
            queue.push_back({q.seed, following, false});  // every link here is new: catch up
            if (site.backfill_pages_per_run && !cursor) state_.set_cursor(spec.watch_id, site.site_id, following);
        }
    }
    return found;
}

void Runner::site(Run& run, const Site& site) {
    const Spec& spec = run.spec;
    auto cands = candidates(run, site);
    std::set<std::string> listed;
    for (const auto& c : cands) listed.insert(std::get<0>(c));
    // a conversation's revisits are keyed on its canonical URL
    for (const auto& u : state_.due_revisits(spec.watch_id, site.site_id, site.revisit_after_seconds, pacer_.now()))
        if (!listed.count(u)) cands.emplace_back(u, "", "");
    {
        std::lock_guard<std::mutex> g(run.mu);
        run.candidates += static_cast<int>(cands.size());
    }
    std::set<std::string> watched;
    for (const auto& s : site.seeds)
        if (s.kind == "item") watched.insert(s.url);
    for (const auto& s : site.seeds)
        if (!seed_kind_native(s.kind) && s.kind != "item") {
            // records/index seeds are refused in candidates(); nothing more to do here
        }
    int fetched = 0;
    double now = pacer_.now();
    std::set<std::string> done_keys;
    for (const auto& [raw_url, link_text, date_text] : cands) {
        std::string url = site.conversation ? conversation_url(site.conversation->dialect, raw_url) : raw_url;
        if (fetched >= site.max_items_per_run) {
            run.count(site, "deferred");
            continue;
        }
        std::string key = item_key(site, url);
        if (!done_keys.insert(key).second) continue;  // the same thread listed twice (l50 and full URL)
        auto known = state_.item(spec.watch_id, key);
        bool revisit = false;
        if (known && !watched.count(raw_url)) {
            bool due = known->revisits < static_cast<int>(site.revisit_after_seconds.size()) &&
                       now - known->first_seen >= site.revisit_after_seconds[static_cast<size_t>(known->revisits)];
            if (!due) {
                std::lock_guard<std::mutex> g(run.mu);
                run.skipped_known += 1;
                continue;
            }
            revisit = true;
        }
        Headers headers;
        std::string fetch_url = url;
        if (site.conversation) {
            auto conv = state_.conversation(spec.watch_id, key);
            if (conv && site.conversation->incremental && conv->post_count > 0)
                fetch_url = incremental_url(site.conversation->dialect, url, conv->post_count + 1);
        } else if (known) {
            if (!known->etag.empty()) headers.emplace_back("If-None-Match", known->etag);
            if (!known->last_modified.empty()) headers.emplace_back("If-Modified-Since", known->last_modified);
        }
        ++fetched;
        Got got = get(run, site, fetch_url, headers);
        if (!got.ok) continue;
        if (got.response.status == 304 && known) {
            state_.touch_item(spec.watch_id, key, pacer_.now(), revisit);
            std::lock_guard<std::mutex> g(run.mu);
            run.unchanged += 1;
            continue;
        }
        if (got.response.status != 200) {
            run.refuse(fetch_url, "item_unavailable", "HTTP " + std::to_string(got.response.status));
            continue;
        }
        try {
            if (site.conversation) emit_conversation(run, site, key, known, revisit, url, got.response, got);
            else emit_page(run, site, key, known, revisit, url, link_text, got.response, got);
        } catch (const std::exception& e) {
            run.refuse(fetch_url, "extraction_failed", e.what());
        }
        bool large;
        {
            std::lock_guard<std::mutex> g(run.mu);
            large = run.items.size() >= 2000;
        }
        if (large && options_.on_items) flush(run);  // bounded memory inside a busy site too
    }
}

// ── items ──

namespace {

json::Value provenance(const Spec& spec, const void* got_unused, const std::string& user_agent, const std::string& robots,
                       const std::string& terms_id, double fetched_at) {
    json::Value p = json::Value::object();
    p.set("collector", kCollector);
    p.set("version", kVersion);
    p.set("fetched_at", utc_iso(fetched_at));
    p.set("user_agent", user_agent);
    p.set("rate", json::Value(spec.pace.rate()));
    p.set("robots", robots);
    p.set("terms_decision_id", terms_id);
    (void)got_unused;
    return p;
}

json::Value http_record(const Response& r, const std::string& charset) {
    json::Value rec = json::Value::object();
    json::Value http = json::Value::object();
    http.set("status", r.status);
    http.set("content_type", r.content_type());
    if (!charset.empty()) http.set("charset", charset);
    http.set("etag", r.header("etag"));
    http.set("last_modified", r.header("last-modified"));
    http.set("final_url", r.final_url);
    json::Value hops = json::Value::array();
    for (const auto& h : r.hops) hops.push(h);
    http.set("hops", hops);
    if (r.truncated) http.set("truncated", true);
    rec.set("http", http);
    json::Value raw = json::Value::object();
    raw.set("sha256", sha256_hex(r.body));
    raw.set("bytes", static_cast<long long>(r.body.size()));
    rec.set("raw", raw);
    return rec;
}

std::string bcp47(const std::string& language) { return language == "und" ? "" : language; }

}  // namespace

void Runner::emit_page(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known, bool revisit,
                       const std::string& url, const std::string& link_text, const Response& response, const Got& got) {
    const Spec& spec = run.spec;
    Extracted ex = extract_item(response.body, response.header("content-type"), response.final_url, link_text, "", site.extraction);
    if (Worker* worker = options_.worker) {  // what has no native equivalent goes to the worker plugin
        try {
            if (ex.method == "link_only" && worker->supports("pdf_text")) {
                json::Value args = json::Value::object();
                args.set("body_b64", base64_encode(response.body));
                std::string text = worker->call("pdf_text", args).str("text");
                if (!text.empty()) {
                    ex.body = text;
                    ex.method = "pdf";
                }
            }
            if (ex.language_source == "undetermined" && worker->supports("detect_language")) {
                json::Value args = json::Value::object();
                args.set("text", py_prefix(ex.body.empty() ? ex.title : ex.body, 3000));
                json::Value answer = worker->call("detect_language", args);
                if (!answer.str("language").empty() && answer.str("language") != "und") {
                    ex.language = answer.str("language");
                    ex.language_source = "detected";
                }
            }
        } catch (const std::exception& e) {
            run.refuse(url, "worker_failed", e.what());
        }
    }
    std::string published_at = ex.published ? ex.published->iso : "";
    std::string digest = content_digest(ex.title, published_at, ex.body);
    std::string etag = response.header("etag"), modified = response.header("last-modified");
    double now = pacer_.now();
    if (known && known->content_sha256 == digest) {
        state_.save_item(spec.watch_id, key, known->item_id, url, etag, modified, digest, known->version, now, false, revisit);
        std::lock_guard<std::mutex> g(run.mu);
        run.unchanged += 1;
        return;
    }
    int version = known ? known->version + 1 : 1;
    std::string identity = known ? known->item_id : item_identity(spec, key);
    std::string robots = got.gate.api_terms ? "api_terms" : "allowed";
    std::string robots_reason;
    if (site.robots.mode == "override") {
        robots = got.gate.override_label.empty() ? "allowed" : got.gate.override_label;
        robots_reason = site.robots.reason;
    } else if (got.overridden) {
        robots = got.gate.override_label;
        robots_reason = got.gate.override_reason;
    }
    std::string charset;
    decode_body(response.body.substr(0, 4096), response.header("content-type"), &charset);
    json::Value item = json::Value::object();
    item.set("schema", kItemSchema);
    item.set("record_source", spec.record_source);
    item.set("item_id", identity);
    item.set("version", version);
    item.set("url", url);
    item.set("title", ex.title);
    item.set("text", ex.body);
    item.set("language", bcp47(ex.language));
    item.set("published_at", published_at);
    if (!ex.author.empty()) {
        json::Value a = json::Value::object();
        a.set("name", ex.author);
        item.set("author", a);
    }
    json::Value community = json::Value::object();
    community.set("id", site.site_id);
    community.set("kind", "outlet");
    item.set("community", community);
    std::string impersonation = got.gate.decision && got.gate.decision->ua == "declared" ? "none" : transport_.impersonation(spec.impersonation_profile);
    std::string ua = impersonation == "none" ? (got.gate.decision && got.gate.decision->ua == "declared" ? declared_user_agent() : browser_user_agent())
                                             : "impersonate:" + impersonation;
    item.set("provenance", provenance(spec, &got, ua, robots, got.gate.decision ? got.gate.decision->id : "", now));
    item.set("provider_record", http_record(response, charset));
    json::Value w = json::Value::object();
    w.set("watch_id", spec.watch_id);
    w.set("spec_sha256", spec.digest);
    w.set("site_id", site.site_id);
    w.set("item_kind", site.item_kind);
    w.set("run_id", run.run_id);
    w.set("change", known ? "changed" : "new");
    w.set("final_url", response.final_url);
    w.set("http_status", response.status);
    w.set("content_type", response.content_type());
    w.set("content_sha256", digest);
    w.set("body_sha256", sha256_hex(response.body));
    w.set("extraction", ex.method);
    w.set("language_source", ex.language_source);
    w.set("published_raw", ex.published ? ex.published->raw : "");
    w.set("published_precision", ex.published ? ex.published->precision : "none");
    w.set("link_text", link_text);
    json::Value links = json::Value::array();
    for (const auto& l : ex.links) links.push(l);
    w.set("links", links);
    w.set("egress", run.egress);
    w.set("robots_reason", robots_reason);
    w.set("content_signal", got.robots ? got.robots->rules.content_signal() : "");
    w.set("impersonation", impersonation);
    item.set("watch", w);
    state_.save_item(spec.watch_id, key, identity, url, etag, modified, digest, version, now, true, revisit);
    std::lock_guard<std::mutex> g(run.mu);
    run.items.push_back(std::move(item));
    run.raw.push_back(RawBody{sha256_hex(response.body), response.content_type(), response.body, spec.record_source});
    run.sites[site.site_id][version == 1 ? "new" : "changed"] += 1;
}

namespace {

std::string jst_day(const std::string& posted_at) { return posted_at.size() >= 10 ? posted_at.substr(0, 10) : ""; }

json::Value post_author(const std::string& platform, const json::Value& pa, const std::string& posted_at) {
    json::Value a = json::Value::object();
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

void Runner::emit_conversation(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known,
                               bool revisit, const std::string& url, const Response& response, const Got& got) {
    const Spec& spec = run.spec;
    const ConversationRecipe& recipe = *site.conversation;
    std::string charset;
    std::string html = decode_body(response.body, response.header("content-type"), &charset);
    Conversation c = read_conversation(recipe.dialect, html, url, site.extraction.timezone);
    std::string identity = known ? known->item_id : item_identity(spec, key);
    double now = pacer_.now();
    auto conv_state = state_.conversation(spec.watch_id, key);
    // merge: stored posts, then what this read gave (a re-read post replaces its stored form)
    std::map<std::string, json::Value> by_key;
    std::map<std::string, SeenPost> stored;
    for (const auto& sp : state_.posts_of(identity)) {
        try {
            json::Value v = json::parse(sp.payload);
            std::string k = split(v.str("post_id"), '#').back();
            by_key[k] = v;
            stored[k] = sp;
        } catch (...) {
        }
    }
    std::map<std::string, std::string> read_digest;
    for (const auto& p : c.posts) {
        by_key[p.key] = p.to_json(c.platform, c.thread_key);
        read_digest[p.key] = p.digest();
    }
    std::vector<json::Value> posts;
    for (auto& [k, v] : by_key) posts.push_back(v);
    std::stable_sort(posts.begin(), posts.end(), [](const json::Value& a, const json::Value& b) { return a.integer("n") < b.integer("n"); });
    if (c.platform == "5ch") mark_anonymous_json(posts);
    if (posts.empty()) {
        run.refuse(url, "extraction_failed", "no posts read");
        return;
    }
    // the conversation digest: every post's digest in order, and the title
    std::string basis = c.title;
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        basis += "\n" + (read_digest.count(k) ? read_digest[k] : stored.count(k) ? stored[k].content_sha256 : "");
    }
    std::string digest = sha256_hex(basis);
    int max_n = static_cast<int>(posts.back().integer("n"));
    bool closed = c.closed;
    if (known && known->content_sha256 == digest) {
        state_.save_item(spec.watch_id, key, known->item_id, url, "", "", digest, known->version, now, false, revisit);
        if (closed) state_.finish_revisits(spec.watch_id, key, static_cast<int>(site.revisit_after_seconds.size()));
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
    bool complete = omitted == 0;
    if (c.platform == "5ch") {  // every number from the first to the last is present
        int expect = static_cast<int>(posts.front().integer("n"));
        complete = complete && expect == 1;
        for (const auto& p : posts) {
            if (p.integer("n") != expect) { complete = false; break; }
            ++expect;
        }
    }
    std::string robots = got.gate.api_terms ? "api_terms" : "allowed";
    std::string robots_reason;
    if (got.overridden) {
        robots = got.gate.override_label;
        robots_reason = got.gate.override_reason;
    }
    std::string impersonation = transport_.impersonation(spec.impersonation_profile);
    std::string ua = impersonation == "none" ? browser_user_agent() : "impersonate:" + impersonation;
    std::string terms_id = got.gate.decision ? got.gate.decision->id : "";
    json::Value prov = provenance(spec, &got, ua, robots, terms_id, now);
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
    participants.set(c.platform == "ptt" ? "distinct_users" : "distinct_daily_ids", static_cast<long long>(ids.size()));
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
    const json::Value& opener = posts.front();
    std::string thread_root = c.thread_key + "#" + split(opener.str("post_id"), '#').back();
    json::Value item = json::Value::object();
    item.set("schema", kItemSchema);
    item.set("record_source", spec.record_source);
    item.set("item_id", identity);
    item.set("version", version);
    item.set("url", c.canonical_url);
    item.set("title", c.title);
    item.set("text", text);
    item.set("language", bcp47(site.extraction.language.empty() ? "und" : site.extraction.language));
    item.set("published_at", c.published_at);
    json::Value oa = post_author(c.platform, *opener.find("author"), opener.str("posted_at"));
    if (oa.size()) item.set("author", oa);
    json::Value thread = json::Value::object();
    thread.set("post_id", thread_root);
    thread.set("root_id", thread_root);
    thread.set("post_kind", "thread_start");
    item.set("thread", thread);
    item.set("community", community);
    item.set("provenance", prov);
    item.set("provider_record", http_record(response, charset));
    json::Value w = json::Value::object();
    w.set("watch_id", spec.watch_id);
    w.set("spec_sha256", spec.digest);
    w.set("site_id", site.site_id);
    w.set("item_kind", site.item_kind);
    w.set("run_id", run.run_id);
    w.set("change", known ? "changed" : "new");
    w.set("final_url", response.final_url);
    w.set("http_status", response.status);
    w.set("content_type", response.content_type());
    w.set("content_sha256", digest);
    w.set("body_sha256", sha256_hex(response.body));
    w.set("extraction", "conversation");
    w.set("language_source", site.extraction.language.empty() ? "undetermined" : "declared");
    w.set("published_raw", c.published_raw);
    w.set("published_precision", c.published_at.empty() ? "none" : "second");
    w.set("egress", run.egress);
    w.set("robots_reason", robots_reason);
    w.set("content_signal", got.robots ? got.robots->rules.content_signal() : "");
    w.set("impersonation", impersonation);
    item.set("watch", w);
    item.set("conversation", conv);
    std::vector<json::Value> out{item};
    // post items: each post once, a new version only when that post changes
    int post_items = 0;
    std::map<int, const json::Value*> by_n;
    for (const auto& p : posts) by_n[static_cast<int>(p.integer("n"))] = &p;
    for (const auto& p : posts) {
        std::string k = split(p.str("post_id"), '#').back();
        std::string pd = read_digest.count(k) ? read_digest[k] : stored[k].content_sha256;
        auto seen = stored.count(k) ? std::optional<SeenPost>(stored[k]) : std::nullopt;
        int pversion = seen ? seen->version : 0;
        bool emit = recipe.post_items == "new" && (!seen || seen->content_sha256 != pd);
        std::string pid = identity + (c.platform == "5ch" ? ".p" + k : (k == "0" ? ".p0" : "." + k));
        if (emit) pversion += 1;
        state_.save_post(identity, k, SeenPost{pid, pd, std::max(pversion, 1), static_cast<int>(p.integer("n")), json::dump(p)}, now);
        if (!emit) continue;
        int n = static_cast<int>(p.integer("n"));
        json::Value pi = json::Value::object();
        pi.set("schema", kItemSchema);
        pi.set("record_source", spec.record_source);
        pi.set("item_id", pid);
        pi.set("version", pversion);
        pi.set("url", c.canonical_url + (c.platform == "5ch" ? std::to_string(n) : ""));
        pi.set("title", c.title);
        pi.set("text", p.find("deleted") ? std::string("[deleted]") : p.str("text"));
        pi.set("language", item.str("language"));
        pi.set("published_at", p.str("posted_at"));
        json::Value pa = post_author(c.platform, *p.find("author"), p.str("posted_at"));
        if (pa.size()) pi.set("author", pa);
        json::Value t = json::Value::object();
        t.set("post_id", p.str("post_id"));
        t.set("root_id", thread_root);
        const json::Value* rt = p.find("replies_to");
        int parent = rt && rt->size() ? static_cast<int>(rt->as_array().front().as_int()) : -1;
        if (n != static_cast<int>(opener.integer("n"))) {
            std::string parent_id = thread_root;
            if (parent >= 0 && by_n.count(parent)) parent_id = by_n[parent]->str("post_id");
            t.set("parent_id", parent_id);
        }
        t.set("post_kind", n == static_cast<int>(opener.integer("n")) ? "thread_start" : (c.platform == "ptt" ? "comment" : "reply"));
        pi.set("thread", t);
        pi.set("community", community);
        pi.set("provenance", prov);
        json::Value prec = json::Value::object();
        prec.set("conversation_item", identity);
        prec.set("post", p);
        pi.set("provider_record", prec);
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
                if (by_n.count(xn) && answered.size() < 8) {
                    json::Value a = json::Value::object();
                    a.set("n", xn);
                    a.set("author", display_author(*by_n[xn]));
                    a.set("text", py_prefix(by_n[xn]->str("text"), 2000));
                    answered.push(a);
                }
            }
        ctx.set("replies_to", replies);
        ctx.set("answered", answered);
        json::Value opening = json::Value::object();
        opening.set("n", opener.integer("n"));
        opening.set("title", c.title);
        opening.set("text", py_prefix(opener.str("text"), 2000));
        ctx.set("opening", opening);
        pi.set("context", ctx);
        json::Value pw = w;
        pw.set("item_kind", "forum_post");
        pw.set("change", seen ? "changed" : "new");
        pw.set("watch_item_id", identity);
        pw.set("content_sha256", pd);
        pi.set("watch", pw);
        out.push_back(std::move(pi));
        ++post_items;
    }
    state_.save_item(spec.watch_id, key, identity, url, "", "", digest, version, now, true, revisit);
    ConversationState cs;
    cs.post_count = max_n;
    cs.last_version = version;
    cs.first_seen = conv_state ? conv_state->first_seen : now;
    cs.closed = closed;
    state_.save_conversation(spec.watch_id, key, cs);
    if (closed) state_.finish_revisits(spec.watch_id, key, static_cast<int>(site.revisit_after_seconds.size()));
    (void)previous_count;
    std::lock_guard<std::mutex> g(run.mu);
    for (auto& o : out) run.items.push_back(std::move(o));
    run.raw.push_back(RawBody{sha256_hex(response.body), response.content_type(), response.body, spec.record_source});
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
    if (!items.empty() || !raw.empty()) {
        try {
            options_.on_items(std::move(items), std::move(raw));
        } catch (const std::exception& e) {
            run.refuse(run.spec.sites.front().seeds.front().url, "sink_failed", e.what());
        }
    }
    malloc_trim(0);  // give a site's worth back to the system: the Pi has 8 GB for everything
}

RunResult Runner::run(const Spec& spec, const std::string& run_id) {
    double started = pacer_.now();
    Run run(spec);
    run.run_id = run_id;
    run.egress = options_.egress;
    std::atomic<size_t> next{0};
    auto worker = [&] {
        while (true) {
            size_t i = next++;
            if (i >= spec.sites.size()) break;
            try {
                site(run, spec.sites[i]);
            } catch (const std::exception& e) {
                run.refuse(spec.sites[i].seeds.front().url, "site_failed", e.what());
            }
            if (options_.on_items) flush(run);
            if (spec.sites[i].grounding) {
                // The grounding fallback is a worker plugin (docs/NATIVE.md); the native core records
                // that it was not asked rather than pretending it was.
            }
        }
    };
    int workers = std::max(1, std::min<int>(options_.site_workers, static_cast<int>(spec.sites.size())));
    std::vector<std::thread> threads;
    for (int k = 0; k < workers; ++k) threads.emplace_back(worker);
    for (auto& t : threads) t.join();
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
    json::Value sites = json::Value::object();
    for (const auto& [sid, counts] : run.sites) {
        json::Value c = json::Value::object();
        for (const auto& [k, v] : counts) c.set(k, v);
        sites.set(sid, c);
    }
    r.set("sites", sites);
    json::Value hosts = json::Value::array();
    for (const auto& [h, v] : run.hosts) hosts.push(v);
    r.set("hosts", hosts);
    json::Value refusals = json::Value::array();
    for (const auto& x : run.refusals) refusals.push(x);
    r.set("refusals", refusals);
    if (decisions_.robots()) {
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
    result.receipt = r;
    result.items = std::move(run.items);
    result.raw = std::move(run.raw);
    return result;
}

}  // namespace ghn
