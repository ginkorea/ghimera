// Included by spec.cpp inside its anonymous namespace: the site settings that decide how pages are
// reached (route, session, browser, links) and the general thread reader. Every one is optional
// and left out of the canonical form when absent, so existing recipes keep their digest.

ThreadField read_field(Model& m, const std::string& key, const std::string& where, bool json) {
    ThreadField field;
    const auto* value = m.get(key);
    if (!value) return field;
    if (value->is_string()) {
        field.selector = m.str(key, "");
    } else if (value->is_object()) {
        Model fm(*value, where + "." + key);
        if (fm.get("selector")) field.selector = fm.str("selector", "");
        if (fm.get("attribute")) field.attribute = fm.str("attribute", "");
        if (fm.get("pattern")) field.pattern = fm.str("pattern", "");
        fm.finish();
        m.put(key, fm.out());
    } else {
        refuse(where + "." + key, "is a selector, or a table of selector, attribute and pattern");
    }
    if (field.empty()) refuse(where + "." + key, "names a selector or an attribute");
    if (json) {
        static const Regex path(R"(\A[A-Za-z0-9_$@-]+(?:\.[A-Za-z0-9_$@-]+)*\z)");
        if (!field.attribute.empty() || !path.search(field.selector))
            refuse(where + "." + key, "is a dotted path when format is json, like user.name");
    } else {
        if (!field.selector.empty()) check_selectors({field.selector}, where + "." + key);
        static const Regex attribute(R"(\A[A-Za-z_][A-Za-z0-9_.:-]*\z)");
        if (!field.attribute.empty() && !attribute.search(field.attribute))
            refuse(where + "." + key + ".attribute", "requires an HTML attribute name");
    }
    if (!field.pattern.empty()) check_patterns({field.pattern}, where + "." + key + ".pattern");
    return field;
}

// {thread}, {page}, {cursor} and the named groups of item_id_pattern; {name:query} percent-encodes.
void check_thread_address(const std::string& value, const std::string& where, const Site& site, bool paging) {
    if (value.empty()) return;
    static const Regex placeholder(R"(\{([A-Za-z_][A-Za-z0-9_]*)(?::query)?\})");
    std::optional<Regex> id;
    if (!site.item_id_pattern.empty()) {
        check_patterns({site.item_id_pattern}, where);
        id.emplace(site.item_id_pattern);
    }
    bool moves = false;
    for (const auto& match : placeholder.finditer(value)) {
        const auto name = match.group(1);
        if (name == "thread") continue;
        if (paging && (name == "page" || name == "cursor")) { moves = true; continue; }
        if (!id || !id->has_group(name)) refuse(where, "{" + name + "} is not a named group of item_id_pattern");
    }
    if (placeholder.sub("", value).find_first_of("{}") != std::string::npos) refuse(where, "has an unreadable placeholder");
    if (paging && !moves) refuse(where, "names {page} or {cursor}");
    if (starts_with(value, "{thread}")) return;
    const auto parts = url_split(value);
    if ((parts.scheme != "https" && parts.scheme != "http") || parts.netloc.find('{') != std::string::npos ||
        !site.allows(url_host(value)))
        refuse(where, "starts with {thread} or an address on one of the site's hosts");
}

json::Value read_thread(const json::Value& raw, const std::string& where, Site& site) {
    Model m(raw, where);
    // A misspelt name is said first: otherwise "body is missing" hides the "bodi" beside it.
    static const std::set<std::string> known{"format", "post", "nested", "title", "next", "list_row", "id", "time", "author",
        "author_id", "body", "parent", "permalink", "opening", "counts", "drop", "numbered", "body_html", "order", "replies_to",
        "anonymous", "closed", "deleted", "growth", "comments_url", "pages", "first_page", "pages_per_visit", "post_items",
        "max_posts", "follow_growth_seconds", "growth_reads_per_run"};
    if (raw.is_object())
        for (const auto& [name, _] : raw.members())
            if (!known.contains(name)) refuse(where + "." + name, "is not a field here (extra fields are refused)");
    ThreadRecipe t;
    ConversationRecipe c;
    c.dialect = "selectors";
    if (m.get("format")) t.json = m.literal("format", "html", {"html", "json"}) == "json";
    const auto text = [&](const char* key, std::string& out) { if (m.get(key)) out = m.str(key, ""); };
    const auto flag = [&](const char* key, bool& out) { if (m.get(key)) out = m.boolean(key, false); };
    const auto number = [&](const char* key, int& out, int low, int high) {
        if (m.get(key)) out = static_cast<int>(m.integer(key, out, low, high));
    };
    t.post = m.str("post", "", true);
    if (t.post.empty()) refuse(where + ".post", "says what one post is");
    static const Regex path(R"(\A[A-Za-z0-9_$@-]+(?:\.[A-Za-z0-9_$@-]+)*\z)");
    text("nested", t.nested);
    text("title", t.title);
    text("next", t.next);
    text("list_row", t.list_row);
    if (t.json) {
        for (const auto* value : {&t.post, &t.nested, &t.title, &t.next})
            if (!value->empty() && !path.search(*value)) refuse(where, "uses dotted paths when format is json, like data.comments");
    } else {
        if (!t.nested.empty()) refuse(where + ".nested", "is for JSON; HTML replies inside a post are found by themselves");
        for (const auto* value : {&t.post, &t.title, &t.next}) if (!value->empty()) check_selectors({*value}, where);
    }
    if (!t.list_row.empty()) check_selectors({t.list_row}, where + ".list_row");
    t.id = read_field(m, "id", where, t.json);
    t.time = read_field(m, "time", where, t.json);
    t.author = read_field(m, "author", where, t.json);
    t.author_id = read_field(m, "author_id", where, t.json);
    t.body = read_field(m, "body", where, t.json);
    t.parent = read_field(m, "parent", where, t.json);
    t.permalink = read_field(m, "permalink", where, t.json);
    if (t.id.empty()) refuse(where + ".id", "says where each post's own id or number is, so it is never collected twice");
    if (t.body.empty()) refuse(where + ".body", "says where each post's text is");
    if (const auto* opening = m.get("opening")) {
        Model om(*opening, where + ".opening");
        t.opening_body = read_field(om, "body", om.where(), t.json);
        t.opening_author = read_field(om, "author", om.where(), t.json);
        t.opening_time = read_field(om, "time", om.where(), t.json);
        if (t.opening_body.empty()) refuse(om.where() + ".body", "says where the opening text is");
        om.finish();
        m.put("opening", om.out());
    }
    if (const auto* counts = m.get("counts")) {
        if (!counts->is_object()) refuse(where + ".counts", "is a table of names and selectors");
        Model cm(*counts, where + ".counts");
        static const Regex name(R"(\A[a-z][a-z0-9_]{0,31}\z)");
        for (const auto& [key, value] : counts->members()) {
            if (!name.search(key)) refuse(cm.where(), "names each count with lower-case letters, like likes");
            t.counts.emplace_back(key, read_field(cm, key, cm.where(), t.json));
        }
        cm.finish();
        m.put("counts", cm.out());
    }
    if (m.get("drop")) {
        t.drop = m.strs("drop");
        if (t.json && !t.drop.empty()) refuse(where + ".drop", "is for HTML pages");
        check_selectors(t.drop, where + ".drop");
    }
    flag("numbered", t.numbered);
    flag("body_html", t.body_html);
    if (t.body_html && !t.json) refuse(where + ".body_html", "is for JSON whose text holds HTML");
    if (m.get("order")) t.newest_first = m.literal("order", "oldest_first", {"oldest_first", "newest_first"}) == "newest_first";
    text("replies_to", t.replies_to);
    text("anonymous", t.anonymous);
    text("closed", t.closed);
    text("deleted", t.deleted);
    text("growth", t.growth);
    for (const auto* pattern : {&t.replies_to, &t.anonymous, &t.closed, &t.deleted, &t.growth})
        if (!pattern->empty()) check_patterns({*pattern}, where);
    text("comments_url", t.comments_url);
    text("pages", t.pages);
    check_thread_address(t.comments_url, where + ".comments_url", site, false);
    check_thread_address(t.pages, where + ".pages", site, true);
    if (t.pages.find("{cursor") != std::string::npos ? t.next.empty() : (!t.pages.empty() && !t.next.empty()))
        refuse(where, "pages with {cursor} needs next; otherwise use either next or pages");
    if (t.newest_first && t.numbered) refuse(where + ".order", "is not needed when posts are numbered");
    number("first_page", t.first_page, 0, 1);
    number("pages_per_visit", t.pages_per_visit, 1, 100);
    if (m.get("post_items")) c.post_items = m.literal("post_items", "new", {"new", "none"});
    number("max_posts", c.max_posts, 1, 20000);
    number("follow_growth_seconds", c.follow_growth_seconds, 600, 604800);
    number("growth_reads_per_run", c.growth_reads_per_run, 1, 500);
    if (c.follow_growth_seconds && t.growth.empty())
        refuse(where + ".follow_growth_seconds", "requires growth, a pattern for the post count shown in the list");
    if (!t.growth.empty() && !c.follow_growth_seconds) c.follow_growth_seconds = 1800;
    m.finish();
    site.thread = std::move(t);
    site.conversation = c;
    return m.out();
}

void read_reach(const json::Value& raw, Model& m, Site& s, const std::string& w, bool v2, bool publisher) {
    const auto wanted = [&](const char* key) {
        if (!raw.has(key)) return false;
        if (!v2) refuse(w + "." + key, "requires ghimera.watch/2");
        return true;
    };
    if (wanted("pace")) {
        s.pace_overrides = *m.get("pace");
        if (!s.pace_overrides.is_object()) refuse(w + ".pace", "is a table like [pace]");
        m.put("pace", s.pace_overrides);
    }
    if (wanted("schedule")) {
        s.schedule = m.str("schedule", "");
        try { Cron::parse(s.schedule); }
        catch (const std::invalid_argument& e) { refuse(w + ".schedule", e.what()); }
    }
    if (wanted("route")) s.via_tor = m.literal("route", "direct", {"direct", "tor"}) == "tor";
    if (wanted("render_when")) s.render_when_needed = m.literal("render_when", "always", {"always", "needed"}) == "needed";
    if (wanted("attended_browser")) s.attended_browser = m.boolean("attended_browser", false);
    if (wanted("discovery_depth")) {
        s.discovery_depth = static_cast<int>(m.integer("discovery_depth", 1, 1, 12));
        if (publisher || s.backfill_pages_per_run || std::any_of(s.seeds.begin(), s.seeds.end(), [](const auto& seed) {
                return seed.kind != "list" && seed.kind != "item" && seed.kind != "feed" && seed.kind != "sitemap";
            }))
            refuse(w + ".discovery_depth", "use ordinary list, item, feed or sitemap seeds without legacy backfill");
    }
    if (wanted("adaptive_revisit")) {
        Model times(*m.get("adaptive_revisit"), w + ".adaptive_revisit");
        auto& policy = s.adaptive_revisit;
        policy.minimum = static_cast<int>(times.integer("min_seconds", 300, 1, 31536000));
        policy.maximum = static_cast<int>(times.integer("max_seconds", 86400, 1, 31536000));
        if (policy.maximum < policy.minimum || !s.revisit_after_seconds.empty() || publisher)
            refuse(times.where(), "use ordinary pages with min_seconds <= max_seconds and no fixed revisit schedule");
        times.finish();
        m.put("adaptive_revisit", times.out());
    }
    if (wanted("explore")) { s.explore = m.strs("explore"); check_patterns(s.explore, w + ".explore"); }
    if (wanted("explore_depth")) s.explore_depth = static_cast<int>(m.integer("explore_depth", 1, 1, 5));
    if (wanted("read_linked")) { s.read_linked = m.strs("read_linked"); check_patterns(s.read_linked, w + ".read_linked"); }
    if (publisher && (!s.explore.empty() || !s.read_linked.empty()))
        refuse(w, "explore and read_linked are for ordinary watches; publisher watches use sitemaps and lists");
    if (wanted("references")) {
        Model rm(*m.get("references"), w + ".references");
        References r;
        r.outside = rm.literal("outside_scope", "refuse", {"refuse", "observed_public"}) == "observed_public";
        r.cited_by = rm.boolean("discover_cited_by", false);
        r.query_template = rm.str("cited_by_query_template", "\"{title}\" \"{url}\" cited by");
        if (r.query_template.find("{title}") == std::string::npos || r.query_template.find("{url}") == std::string::npos ||
            replace_all(replace_all(r.query_template, "{title}", ""), "{url}", "").find_first_of("{}") != std::string::npos)
            refuse(rm.where() + ".cited_by_query_template", "uses {title} and {url}, and no other name in braces");
        const auto number = [&](const char* key, int& out, int high) { out = static_cast<int>(rm.integer(key, out, 1, high)); };
        number("max_query_title_chars", r.max_query_title_chars, 1000);
        number("max_hops", r.max_hops, 5);
        number("max_parents", r.max_parents, 500);
        number("max_candidates_per_parent", r.max_candidates_per_parent, 100);
        number("max_queued_per_run", r.max_queued_per_run, 5000);
        number("max_extra_hosts", r.hosts.max_new_hosts, 500);
        check_host_list(r.hosts.allow = rm.strs("allowed_hosts"), rm.where() + ".allowed_hosts");
        check_host_list(r.hosts.deny = rm.strs("denied_hosts"), rm.where() + ".denied_hosts");
        if (!r.cited_by && !(r.outside && !s.read_linked.empty()))
            refuse(rm.where(), "needs discover_cited_by = true, or outside_scope = \"observed_public\" with read_linked");
        rm.finish();
        m.put("references", rm.out());
        s.references = std::move(r);
    }
    if (wanted("keep")) {
        Model km(*m.get("keep"), w + ".keep");
        Selection keep;
        if (km.get("languages")) keep.languages = km.strs("languages");
        if (km.get("keywords")) keep.keywords = km.strs("keywords");
        static const Regex language(R"(\A[a-z]{2,3}\z)");
        for (const auto& code : keep.languages)
            if (!language.search(code)) refuse(km.where() + ".languages", "names two- or three-letter codes, like ja");
        for (const auto& word : keep.keywords) if (py_strip(word).empty()) refuse(km.where() + ".keywords", "holds an empty word");
        if (keep.languages.empty() && keep.keywords.empty()) refuse(km.where(), "names languages or keywords");
        km.finish();
        m.put("keep", km.out());
        s.selection = std::move(keep);
    }
    if (wanted("session")) {
        Model sm(*m.get("session"), w + ".session");
        s.session_reason = sm.str("reason", "", true);
        if (py_strip(s.session_reason).empty()) refuse(sm.where() + ".reason", "says whose session this is and why it is used");
        const bool allow_http = sm.get("allow_http") && sm.boolean("allow_http", false);
        const auto* headers = sm.get("headers");
        if (!headers || !headers->is_array() || headers->as_array().empty()) refuse(sm.where() + ".headers", "names at least one header");
        auto list = json::Value::array();
        for (const auto& header : headers->as_array()) {
            Model hm(header, sm.where() + ".headers");
            SessionHeader h;
            h.name = ascii_lower(hm.str("name", "", true));
            h.env = hm.str("env", "", true);
            h.allow_http = allow_http;
            h.hosts = hm.get("hosts") ? hm.strs("hosts") : s.hosts;
            if (h.hosts.empty() || std::any_of(h.hosts.begin(), h.hosts.end(), [&](const auto& host) {
                    return std::find(s.hosts.begin(), s.hosts.end(), host) == s.hosts.end();
                })) refuse(hm.where() + ".hosts", "each is one of the site's hosts");
            if (hm.get("paths")) h.path_prefixes = hm.strs("paths");
            static const Regex allowed(R"(\A(?:authorization|cookie|x-[a-z0-9-]{1,60})\z)");
            static const Regex env(R"(\A[A-Z_][A-Z0-9_]{0,127}\z)");
            if (!allowed.search(h.name) || starts_with(h.name, "x-forwarded-") || h.name == "x-real-ip")
                refuse(hm.where() + ".name", "is authorization, cookie or an x- header");
            if (!env.search(h.env)) refuse(hm.where() + ".env", "names the environment variable that holds the value, never the value");
            if (h.path_prefixes.empty()) refuse(hm.where() + ".paths", "names at least one path");
            for (const auto& path : h.path_prefixes)
                if (!starts_with(path, "/") || path.find_first_of("?#%\\") != std::string::npos || path.find("..") != std::string::npos)
                    refuse(hm.where() + ".paths", "names plain paths that start with /");
            // Two secrets under one name must never both fit an address.
            for (const auto& other : s.session_headers)
                if (other.name == h.name &&
                    std::any_of(h.hosts.begin(), h.hosts.end(), [&](const auto& host) { return std::find(other.hosts.begin(), other.hosts.end(), host) != other.hosts.end(); }) &&
                    std::any_of(h.path_prefixes.begin(), h.path_prefixes.end(), [&](const auto& a) {
                        return std::any_of(other.path_prefixes.begin(), other.path_prefixes.end(), [&](const auto& b) { return under_path(a, b) || under_path(b, a); });
                    })) refuse(hm.where() + ".name", "repeats for the same host and path");
            hm.finish();
            list.push(hm.out());
            s.session_headers.push_back(std::move(h));
        }
        sm.put("headers", std::move(list));
        sm.finish();
        m.put("session", sm.out());
    }
}

void check_reach(const Site& s, const std::string& w, bool publisher) {
    const bool special = s.first_alert || s.naver || s.discord_messages || !s.discord_public_paths.empty();
    bool pages_only = !special;
    for (const auto& seed : s.seeds)
        pages_only &= seed.kind == "item" || seed.kind == "list" || seed.kind == "feed" || seed.kind == "sitemap" || seed.kind == "search" ||
                      seed.kind == "json";
    for (const auto& host : s.hosts)
        if (ends_with(host, ".onion") && !s.via_tor) refuse(w + ".hosts", "an .onion host needs route = \"tor\"");
    const bool tor_reads = !special && std::all_of(s.seeds.begin(), s.seeds.end(), [](const Seed& seed) {
        return seed.kind != "youtube_atom" && seed.kind != "jetstream" && seed.kind != "telegram" && seed.kind != "ranked_html";
    });
    if (s.via_tor && !tor_reads)
        refuse(w + ".route", "tor reads pages, lists, feeds, sitemaps, search answers, records, indexes and APIs, not a platform's own seeds");
    if (!s.session_headers.empty()) {
        if (!pages_only || s.attended_browser || !s.cookies.empty())
            refuse(w + ".session", "is for ordinary pages, without cookies or attended_browser");
        if (std::any_of(s.hosts.begin(), s.hosts.end(), [](const auto& host) { return starts_with(host, "."); }))
            refuse(w + ".session", "requires exact hosts, so a session never reaches another site");
        for (const auto& seed : s.seeds) {
            const auto at = url_split(seed.url);
            for (const auto& h : s.session_headers)
                if (at.scheme == "http" && !h.allow_http && std::find(h.hosts.begin(), h.hosts.end(), at.hostname()) != h.hosts.end() &&
                    std::any_of(h.path_prefixes.begin(), h.path_prefixes.end(), [&](const auto& path) { return under_path(at.path, path); }))
                    refuse(w + ".session.allow_http", "must be true to send a session over plain http, and " + seed.url + " is plain http");
        }
    }
    if (s.attended_browser && (!pages_only || s.render_html || !s.cookies.empty()))
        refuse(w + ".attended_browser", "is for ordinary pages, without cookies or render_html");
    if (s.render_when_needed && !s.render_html) refuse(w + ".render_when", "requires render_html = true");
    if (s.explore.empty() && s.explore_depth != 1) refuse(w + ".explore_depth", "requires explore");
    const auto has = [&](const char* kind) {
        return std::any_of(s.seeds.begin(), s.seeds.end(), [&](const Seed& seed) { return seed.kind == kind; });
    };
    if (!s.explore.empty() && !has("list") && !has("json")) refuse(w + ".explore", "requires a list or json seed");
    if (s.thread) {
        if (!pages_only) refuse(w + ".thread", "uses item, list, feed, sitemap and search seeds");
        if (!s.thread->growth.empty() && !has("list")) refuse(w + ".thread.growth", "requires a list seed");
        if (!s.read_linked.empty()) refuse(w + ".read_linked", "is for articles, not threads");
    }
    const bool open_web = std::any_of(s.seeds.begin(), s.seeds.end(), [](const Seed& seed) { return seed.elsewhere.has_value(); });
    if ((s.references || open_web) && (!pages_only || publisher || s.thread || s.conversation))
        refuse(w, "open_web and references are for ordinary pages, not forums or publisher watches");
    if (has("search") && publisher) refuse(w + ".seeds", "search seeds are for ordinary watches");
    if (has("search") && (s.naver || s.first_alert)) refuse(w + ".seeds", "search seeds stand on their own");
}
