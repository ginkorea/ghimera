// Included by runner.cpp: searches, and pages found on hosts that are not one of a site's own.
//
// Such a page first waits under "<site>.waiting". When its host has a recorded terms decision, is within
// the recipe's lists, and there is room for a new host, it moves to "<site>.elsewhere", a site made here
// that carries none of the recipe's cookies, sessions or selectors. A host without a decision is named
// once in the receipt and is not contacted; its pages wait for the decision.

struct Runner::Asked {
    bool answered = false;     // an engine searched, whatever it found
    bool listed = true;        // the worker's answer held a list
    bool well_formed = true;   // and kept to the worker's protocol
    std::string refused, detail;
    std::vector<SearchHit> hits;
};

namespace {

const std::string kElsewhere = ".elsewhere", kWaiting = ".waiting";

std::string elsewhere_key(const Site& home, const std::string& url) {
    return home.site_id + kElsewhere + ":" + canonical_url(url);
}

const Site& home_of(const Spec& spec, const Site& site) {
    if (site.elsewhere)
        for (const auto& home : spec.sites) if (home.site_id + kElsewhere == site.site_id) return home;
    return site;
}

const ElsewhereRule* rule_for(const Site& home, const std::string& how, const std::string& host) {
    if (how != "search") return home.references && home.references->outside && home.references->hosts.permits(host) ? &home.references->hosts : nullptr;
    const ElsewhereRule* widest = nullptr;
    for (const auto& seed : home.seeds)
        if (seed.elsewhere && seed.elsewhere->permits(host) && (!widest || seed.elsewhere->max_new_hosts > widest->max_new_hosts)) widest = &*seed.elsewhere;
    return widest;
}

}  // namespace

bool Runner::searchable() const {
    return options_.search || (options_.worker && options_.worker->supports("ground_search"));
}

Runner::Asked Runner::ask_search(Run& run, const std::string& query, const std::string& language, int results,
                                 const std::string& progress) {
    Asked out;
    const double timeout = options_.request_time ? std::min(300.0, options_.request_time()) : 300.0;
    if (options_.search) {
        SearchAsk ask;
        ask.text = query;
        ask.language = language;
        ask.results = results;
        ask.timeout_seconds = timeout;
        ask.now = pacer_.now();
        ask.cancelled = options_.cancelled;
        const auto turn = run.log ? run.log->search_turn(ask) : std::unique_lock<std::mutex>();
        auto found = options_.search->find(ask, state_, run.search_use, progress);
        out.answered = found.refused.empty();
        out.refused = std::move(found.refused);
        out.detail = std::move(found.detail);
        out.hits = std::move(found.hits);
        return out;
    }
    auto args = json::Value::object();
    args.set("query", query);
    args.set("results", results);
    args.set("timeout_seconds", timeout);
    json::Value answer;
    try {
        answer = run.call_worker(*options_.worker, "ground_search", std::move(args), timeout, options_.cancelled);
    } catch (const std::exception&) {
        out.refused = "search_failed";
        out.detail = "the search provider gave no answer";
        return out;
    }
    out.answered = true;
    const auto* leads = answer.find("leads");
    const auto provider = answer.str("provider");
    out.listed = leads && leads->is_array();
    out.well_formed = out.listed && leads->size() <= static_cast<size_t>(results) && !provider.empty() && provider.size() <= 300;
    if (out.listed)
        for (const auto& lead : leads->as_array()) out.hits.push_back({lead.str("url"), lead.str("title"), "", {}, provider});
    return out;
}

std::vector<std::tuple<std::string, std::string, std::string>> Runner::search_leads(Run& run, const Site& site, const Seed& seed) {
    std::vector<std::tuple<std::string, std::string, std::string>> out;
    if (site.elsewhere) return out;
    const auto scope = "search_asked:" + run.spec.watch_id;
    const auto key = sha256_hex(site.site_id + "\n" + seed.query);
    const double now = pacer_.now();
    if (const auto asked = state_.control_get(scope, key); asked && now - std::stod(*asked) < seed.every_seconds) return out;
    if (!searchable()) {
        run.refuse(seed.url, "search_unavailable", "no search provider is attached to this collector");
        return out;
    }
    if (options_.request_time && options_.request_time() < 1) return out;
    const auto progress = run.spec.watch_id + ":" + key;
    const auto answer = ask_search(run, seed.query, seed.language, seed.results, progress);
    if (!answer.answered) {
        run.refuse(seed.url, answer.refused, answer.detail);
        return out;
    }
    // Asked, whatever came back: a paid search is never repeated because its answers did not fit.
    state_.control_set(scope, key, std::to_string(now));
    run.count(site, "searches");
    if (!answer.listed) {
        run.refuse(seed.url, "search_failed", "the search answer has no list of pages");
        return out;
    }
    int fresh = 0;
    for (const auto& hit : answer.hits) {
        const auto url = url_defrag(hit.url);
        auto note = json::Value::object();
        note.set("how", "search");
        note.set("query", seed.query);
        note.set("provider", hit.provider);
        if (!hit.index.is_null()) note.set("index", hit.index);
        const bool follows = site.follow.empty() || std::any_of(site.follow.begin(), site.follow.end(),
            [&](const auto& p) { return Regex(p).search(url).has_value(); });
        if (public_http_host(url).empty() || !follows || !link_admitted(site, url)) {
            const auto held = seed.elsewhere ? hold_elsewhere(run, site, url, std::move(note)) : std::nullopt;
            run.count(site, held ? "search_answers_open_web" : "search_answers_elsewhere");
            fresh += held.value_or(false);
            continue;
        }
        if (options_.search) {
            const auto lead = page_item_key(run.spec, site, url);
            if (!state_.item(run.spec.watch_id, lead) && !state_.control_get("found_by:" + run.spec.watch_id, lead)) {
                state_.control_set("found_by:" + run.spec.watch_id, lead, json::dump(note));
                ++fresh;
            }
        }
        out.emplace_back(url, "", "");  // a provider's title is not the page's own words
    }
    if (options_.search) options_.search->learned(state_, progress, fresh);
    run.count(site, "search_answers", static_cast<int>(out.size()));
    return out;
}

json::Value Runner::found_by(const Run& run, const Site& site, const std::string& key) {
    const bool searches = options_.search && std::any_of(site.seeds.begin(), site.seeds.end(), [](const auto& seed) { return seed.kind == "search"; });
    if (!site.elsewhere && !site.references && !searches) return {};
    const auto held = state_.control_get("found_by:" + run.spec.watch_id, key);
    return held ? json::parse(*held) : json::Value();
}

// Keeps a page on another host until that host may be read. True: it is new. False: it is known already.
// Nothing: the recipe leaves it out.
std::optional<bool> Runner::hold_elsewhere(Run& run, const Site& home, const std::string& url, json::Value note) {
    const auto host = public_http_host(url);
    const auto& spec = run.spec;
    if (host.empty() || (ends_with(host, ".onion") && !home.via_tor) || !rule_for(home, note.str("how"), host) ||
        std::any_of(spec.sites.begin(), spec.sites.end(), [&](const Site& one) { return one.allows(host); }) ||
        std::any_of(home.stop.begin(), home.stop.end(), [&](const auto& p) { return Regex(p).search(url).has_value(); }) ||
        state_.watch_frontier_full(spec.watch_id, home.site_id + kWaiting)) return std::nullopt;
    const auto key = elsewhere_key(home, url);
    if (state_.item(spec.watch_id, key) || state_.control_get("found_by:" + spec.watch_id, key)) return false;
    const State::PublisherLead lead{url, "", ""};
    state_.queue_watch_leads(spec.watch_id, home.site_id + kWaiting, {&lead, 1}, pacer_.now());
    state_.control_set("found_by:" + spec.watch_id, key, json::dump(note));
    return true;
}

// A page that moved to a host nobody has decided on starts again there, as a page still to be read.
void Runner::move_elsewhere(Run& run, const Site& site, const std::string& url, const std::string& target) {
    const auto& home = home_of(run.spec, site);
    auto note = found_by(run, site, elsewhere_key(home, url));
    if (note.is_null()) return;
    note.erase("tries");
    note.set("moved_from", url);
    if (url_split(url).scheme == "http" || url_split(target).scheme == "https") hold_elsewhere(run, home, target, std::move(note));
    state_.finish_watch_lead(run.spec.watch_id, site.site_id, url);
    run.count(site, "moved_to_another_host");
}

// A page found this way is asked for three times and then let go.
bool Runner::try_elsewhere(const Run& run, const std::string& key) {
    const auto scope = "found_by:" + run.spec.watch_id;
    const auto held = state_.control_get(scope, key);
    if (!held) return true;
    auto note = json::parse(*held);
    const auto tries = note.integer("tries");
    if (tries >= 3) return false;
    note.set("tries", tries + 1);
    state_.control_set(scope, key, json::dump(note));
    return true;
}

void Runner::read_elsewhere(Run& run, const Site& home) {
    const bool open = std::any_of(home.seeds.begin(), home.seeds.end(), [](const Seed& seed) { return seed.elsewhere.has_value(); });
    if (!open && !home.references) return;
    const auto stopped = [&] { return options_.cancelled && options_.cancelled(); };
    const auto& spec = run.spec;
    if (home.references && home.references->cited_by && !stopped()) ask_citing(run, home);
    if (stopped()) return;

    Site found;
    found.elsewhere = true;
    found.site_id = home.site_id + kElsewhere;
    found.via_tor = home.via_tor;
    found.extraction.timezone = home.extraction.timezone;
    found.item_kind = home.item_kind;
    found.selection = home.selection;
    found.stop = home.stop;
    found.read_linked = home.read_linked;
    found.references = home.references;
    found.revisit_after_seconds = home.revisit_after_seconds;
    found.max_items_per_run = home.max_items_per_run;
    Seed queue;
    queue.kind = "search";
    queue.url = home.seeds.front().url;
    found.seeds.push_back(std::move(queue));

    const auto hosts = "elsewhere_host:" + spec.watch_id;
    const auto prefix = home.site_id + ":";
    for (auto after = prefix;;) {
        const auto rows = state_.control_list(hosts, after, 500);
        for (const auto& [key, _] : rows)
            if (starts_with(key, prefix)) found.hosts.push_back(key.substr(prefix.size()));
        if (rows.size() < 500 || !starts_with(rows.back().first, prefix)) break;
        after = rows.back().first;
    }
    constexpr int batch = 1000;
    const auto waiting = state_.pending_watch_leads(spec.watch_id, home.site_id + kWaiting, batch);
    std::map<std::string, std::pair<std::string, int>> undecided;  // host: a page, how many
    std::map<bool, int> new_hosts;                                  // by search, or by reference
    for (const auto& lead : waiting) {
        const auto& url = std::get<0>(lead);
        const auto host = public_http_host(url);
        const auto how = found_by(run, found, elsewhere_key(home, url)).str("how");
        const auto drop = [&] { state_.finish_watch_lead(spec.watch_id, home.site_id + kWaiting, url); };
        const auto* rule = rule_for(home, how, host);
        if (!rule) { drop(); continue; }
        const auto gate = decisions_.gate(spec.record_source, host);
        if (gate.code == "terms_undecided") {
            auto& held = undecided[host];
            if (!held.second++) held.first = url;
            // With more waiting than one look takes in, the rest get their turn next time.
            if (waiting.size() == batch) state_.attempt_watch_lead(spec.watch_id, home.site_id + kWaiting, url, pacer_.now());
            continue;
        }
        if (!gate.ok) {
            run.count(home, "elsewhere_refused_by_decision");
            drop();
            continue;
        }
        if (!found.allows(host)) {
            auto& used = new_hosts[how == "search"];
            if (used >= rule->max_new_hosts) { run.count(home, "elsewhere_host_waits_for_room"); continue; }
            ++used;
            state_.control_set(hosts, prefix + host, utc_iso(pacer_.now()));
            found.hosts.push_back(host);
        }
        state_.queue_watch_leads(spec.watch_id, found.site_id, {&lead, 1}, pacer_.now());
        drop();
    }
    for (const auto& [host, held] : undecided)
        run.await_decision(held.first, "waiting for a decision; pages found there: " + std::to_string(held.second));
    if (!found.hosts.empty()) site(run, found);
}

// ── what a page cites, and what cites it ──

bool Runner::queue_reference(Run& run, const Site& home, const std::string& parent, const std::string& url, json::Value note) {
    const auto& policy = *home.references;
    const auto& spec = run.spec;
    Run::ReferenceUse* use;
    {
        std::lock_guard<std::mutex> g(run.mu);
        use = &run.references[home.site_id];
    }
    if (use->queued >= policy.max_queued_per_run ||
        (!use->parents.contains(parent) && use->parents.size() >= static_cast<size_t>(policy.max_parents))) {
        run.count(home, "references_over_limit");
        return false;
    }
    bool added = false;
    if (link_admitted(home, url)) {
        const auto key = page_item_key(spec, home, url);
        if (state_.item(spec.watch_id, key) || state_.control_get("found_by:" + spec.watch_id, key)) return false;
        const State::PublisherLead lead{url, "", ""};
        state_.queue_watch_leads(spec.watch_id, home.site_id, {&lead, 1}, pacer_.now());
        state_.control_set("found_by:" + spec.watch_id, key, json::dump(note));
        added = true;
    } else {
        added = hold_elsewhere(run, home, url, std::move(note)).value_or(false);
    }
    if (!added) return false;
    use->parents.insert(parent);
    ++use->queued;
    return true;
}

void Runner::queue_linked(Run& run, const Site& site, const std::string& key, const std::string& url,
                          const std::vector<std::string>& links) {
    const auto scope = "linked_from:" + run.spec.watch_id;
    const auto& home = home_of(run.spec, site);
    // One step from an item, never a crawl, unless linked_depth or references.max_hops says otherwise.
    // A page met twice keeps its first distance.
    const auto depths = "linked_depth:" + run.spec.watch_id;
    const auto hop = state_.control_get(scope, key) ? std::stoll(state_.control_get(depths, key).value_or("1"))
                                                   : found_by(run, site, key).integer("hop");
    const bool cites = home.references && hop < home.references->max_hops;
    if (hop >= home.linked_depth && !cites) return;
    const size_t most = home.max_links_per_page ? static_cast<size_t>(home.max_links_per_page) : 50;
    std::vector<State::PublisherLead> leads;
    int outside = 0;
    for (const auto& link : links) {
        const auto target = url_defrag(link);
        if (leads.size() >= most) break;
        if (std::none_of(home.read_linked.begin(), home.read_linked.end(),
                [&](const auto& p) { return Regex(p).search(target).has_value(); })) continue;
        if (!link_admitted(home, target) || hop >= home.linked_depth) {
            if (!cites || outside >= home.references->max_candidates_per_parent) continue;
            auto note = json::Value::object();
            note.set("how", "linked");
            note.set("page", url);
            note.set("hop", hop + 1);
            outside += queue_reference(run, home, key, target, std::move(note));
            continue;
        }
        const auto linked = page_item_key(run.spec, home, target);
        if (linked == key || state_.item(run.spec.watch_id, linked) || state_.control_get(scope, linked)) continue;
        state_.control_set(scope, linked, url);
        if (hop) state_.control_set(depths, linked, std::to_string(hop + 1));
        leads.emplace_back(target, "", "");
    }
    if (outside) run.count(home, "linked_elsewhere", outside);
    if (leads.empty()) return;
    state_.queue_watch_leads(run.spec.watch_id, home.site_id, leads, pacer_.now());
    run.count(home, "linked_queued", static_cast<int>(leads.size()));
}

void Runner::want_citing(Run& run, const Site& site, const std::string& key, const std::string& url, const std::string& title) {
    const auto& home = home_of(run.spec, site);
    const auto hop = state_.control_get("linked_from:" + run.spec.watch_id, key) ? 1 : found_by(run, site, key).integer("hop");
    if (hop >= home.references->max_hops) return;
    const auto scope = "citing_due:" + run.spec.watch_id;
    const auto prefix = home.site_id + ":";
    const auto due = state_.control_list(scope, prefix, home.references->max_parents);
    if (std::count_if(due.begin(), due.end(), [&](const auto& row) { return starts_with(row.first, prefix); }) >= home.references->max_parents) {
        run.count(home, "citing_over_limit");
        return;
    }
    auto page = json::Value::object();
    page.set("url", url);
    page.set("title", py_prefix(title, static_cast<size_t>(home.references->max_query_title_chars)));
    page.set("hop", hop);
    state_.control_set(scope, prefix + key, json::dump(page));
}

void Runner::ask_citing(Run& run, const Site& home) {
    const auto& policy = *home.references;
    const auto scope = "citing_due:" + run.spec.watch_id;
    const auto prefix = home.site_id + ":";
    for (const auto& [row, value] : state_.control_list(scope, prefix, policy.max_parents)) {
        if (!starts_with(row, prefix) || (options_.cancelled && options_.cancelled())) return;
        const auto page = json::parse(value);
        const auto url = page.str("url");
        if (!searchable()) {
            run.refuse(url, "search_unavailable", "no search provider is attached to this collector");
            return;
        }
        // The address goes in first: a title may itself hold {url}.
        const auto [before, after] = [&] {
            const auto text = replace_all(policy.query_template, "{url}", url);
            const auto at = text.find("{title}");
            return std::pair{text.substr(0, at), text.substr(at + 7)};
        }();
        const auto query = before + page.str("title") + replace_all(after, "{title}", page.str("title"));
        const auto answer = ask_search(run, query, "", policy.max_candidates_per_parent + 1);
        if (!answer.answered) {
            run.refuse(url, answer.refused, answer.detail);
            if (answer.refused == "search_limit" || (options_.cancelled && options_.cancelled())) return;  // asked again when there is room
        }
        state_.control_erase(scope, row);
        if (!answer.answered) continue;
        run.count(home, "citing_searches");
        int queued = 0;
        for (const auto& hit : answer.hits) {
            const auto target = url_defrag(hit.url);
            if (queued >= policy.max_candidates_per_parent) break;
            if (public_http_host(target).empty() || canonical_url(target) == canonical_url(url)) continue;
            auto note = json::Value::object();
            note.set("how", "cited_by");
            note.set("page", url);
            note.set("query", query);
            note.set("provider", hit.provider);
            if (!hit.index.is_null()) note.set("index", hit.index);
            note.set("hop", page.integer("hop") + 1);
            queued += queue_reference(run, home, row, target, std::move(note));
        }
        if (queued) run.count(home, "citing_pages_queued", queued);
    }
}
