// Included by spec.cpp inside its anonymous namespace: limits on what is asked for and accepted, the
// name the collector gives, Tor's rules, conditional requests, and lists that are JSON APIs. Every
// setting is optional and left out of the canonical form when absent.

std::string read_user_agent(Model& m, const std::string& where) {
    const auto text = m.str("user_agent", "");
    static const Regex line(R"(\A[!-~](?:[ -~]{0,298}[!-~])?\z)");
    if (!line.search(text)) refuse(where + ".user_agent", "is one line of plain text, at most 300 characters");
    if (text.find('@') != std::string::npos) refuse(where + ".user_agent", "carries no e-mail address; give a web page instead");
    return text;
}

TorRules read_tor(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    TorRules tor;
    const auto flag = [&](const char* key, bool& value) { if (m.get(key)) value = m.boolean(key, value); };
    flag("open_web", tor.open_web);
    flag("onion", tor.onion);
    flag("cross_network_redirects", tor.cross_network_redirects);
    flag("fresh_circuit", tor.fresh_circuit);
    flag("check_address", tor.check_address);
    if (m.get("connect_timeout_seconds")) tor.connect_timeout = m.flt("connect_timeout_seconds", 20, 1, true, 300);
    if (!tor.open_web && !tor.onion) refuse(where, "leaves nothing to read: allow open_web, onion or both");
    m.finish();
    out = m.out();
    return tor;
}

// A path into JSON: dotted, or a list of exact names where a name holds a dot.
std::vector<std::string> read_json_path(Model& m, const char* key) {
    const auto* value = m.get(key);
    if (!value) return {};
    const auto path = value->is_array() ? m.strs(key) : split(m.str(key, ""), '.');
    if (path.empty() || std::any_of(path.begin(), path.end(), [](const auto& part) { return part.empty(); }))
        refuse(m.where() + "." + key, "is a path like results or meta.next, or a list of exact names");
    return path;
}

void read_listing(const json::Value& raw, Model& m, Seed& s, const std::string& where, bool v2) {
    const bool json = s.kind == "json";
    if (json && !v2) refuse(where + ".kind", "json seeds require ghimera.watch/2");
    for (const char* key : {"links", "title", "keep_document", "attachments"}) {
        if (!raw.has(key)) continue;
        if (!v2) refuse(where + "." + key, "requires ghimera.watch/2");
        const std::string_view name = key;
        if (name == "attachments" ? s.kind != "feed" : name == "keep_document" ? !s.lists_entries() : !json)
            refuse(where + "." + key, name == "attachments" ? "is for feed seeds" : name == "keep_document" ? "is for feed and json seeds" : "is for json seeds");
    }
    if (m.get("keep_document")) s.keep_document = m.boolean("keep_document", false);
    if (m.get("attachments")) s.attachments = m.boolean("attachments", false);
    if (!json) return;
    if (m.get("title")) s.title = m.str("title", "");
    if (s.keep_document && py_strip(s.title).empty()) refuse(where + ".title", "names the document that keep_document makes");
    const auto* links = m.get("links");
    if (!links || !links->is_array() || links->as_array().empty()) refuse(where + ".links", "says where the answer names its addresses");
    auto out = json::Value::array();
    for (const auto& one : links->as_array()) {
        Model lm(one, where + ".links[" + std::to_string(s.links.size()) + "]");
        ApiLinks link;
        link.relation = lm.literal("relation", "result", {"result", "references", "cited_by", "pagination"});
        link.rows = read_json_path(lm, "rows");
        link.url = read_json_path(lm, "url");
        link.title = read_json_path(lm, "title");
        link.content = read_json_path(lm, "content");
        link.date = read_json_path(lm, "date");
        link.id = read_json_path(lm, "id");
        if (link.rows.empty() && link.url.empty()) refuse(lm.where(), "names rows, url or both");
        if (lm.get("address")) {
            link.address = lm.str("address", "");
            const auto at = link.address.find("{value}");
            const auto filled = replace_all(link.address, "{value}", "identifier");
            if (at == std::string::npos || link.address.find("{value}", at + 1) != std::string::npos || filled.find_first_of("{}") != std::string::npos ||
                !is_authored_http_url(filled) || url_split(filled).has_fragment || url_host(filled) != url_host(replace_all(link.address, "{value}", "other")))
                refuse(lm.where() + ".address", "is an http(s) address with {value} once, after the host");
        }
        lm.finish();
        out.push(lm.out());
        s.links.push_back(std::move(link));
    }
    m.put("links", std::move(out));
}

void read_fetching(const json::Value& raw, Model& m, Site& s, const std::string& w, bool v2) {
    const auto wanted = [&](const char* key) {
        if (!raw.has(key)) return false;
        if (!v2) refuse(w + "." + key, "requires ghimera.watch/2");
        return true;
    };
    if (wanted("user_agent")) s.user_agent = read_user_agent(m, w);
    if (wanted("ports")) {
        s.ports = m.ints("ports", {});
        if (s.ports.empty() || std::any_of(s.ports.begin(), s.ports.end(), [](int port) { return port < 1 || port > 65535; }))
            refuse(w + ".ports", "lists ports from 1 to 65535");
    }
    if (wanted("content_types")) {
        s.content_types = m.strs("content_types");
        static const Regex type(R"(\A[a-z0-9][a-z0-9.+-]*/[a-z0-9][a-z0-9.+-]*\z)");
        if (s.content_types.empty()) refuse(w + ".content_types", "names at least one type, like text/html");
        for (const auto& one : s.content_types) if (!type.search(one)) refuse(w + ".content_types", "names types like text/html, without parameters");
    }
    if (wanted("validator_max_age_seconds"))
        s.validator_max_age = static_cast<int>(m.integer("validator_max_age_seconds", 0, 60, 31536000));
    if (wanted("max_links_per_page")) s.max_links_per_page = static_cast<int>(m.integer("max_links_per_page", 0, 1, 10000));
    if (wanted("linked_depth")) s.linked_depth = static_cast<int>(m.integer("linked_depth", 1, 1, 5));
    if (wanted("tor")) {
        json::Value out;
        s.tor = read_tor(*m.get("tor"), w + ".tor", out);
        m.put("tor", std::move(out));
    }
}

void read_robots_fetching(Model& rm, Robots& robots, const std::string& where, bool v2) {
    const auto wanted = [&](const char* key) {
        if (!rm.get(key)) return false;
        if (!v2) refuse(where + "." + key, "requires ghimera.watch/2");
        return true;
    };
    if (wanted("name")) {
        robots.name = rm.str("name", "ghimera");
        static const Regex token(R"(\A[A-Za-z_-]{1,64}\z)");
        if (!token.search(robots.name)) refuse(where + ".name", "is the name robots.txt knows the collector by: letters, _ and -");
    }
    if (wanted("cache_seconds")) robots.cache_seconds = static_cast<int>(rm.integer("cache_seconds", 3600, 60, 86400));
    if (wanted("when_refused")) robots.closed_when_refused = rm.literal("when_refused", "open", {"open", "closed"}) == "closed";
}

void check_fetching(const Site& s, const std::string& w, bool publisher) {
    if (publisher && std::any_of(s.seeds.begin(), s.seeds.end(), [](const Seed& seed) { return seed.kind == "json" || seed.keep_document || seed.attachments; }))
        refuse(w + ".seeds", "json seeds, keep_document and attachments are for ordinary watches");
    for (const auto& host : s.hosts)
        if (ends_with(host, ".onion") && !starts_with(host, ".") && !is_onion_v3(host))
            refuse(w + ".hosts", "'" + host + "' is not a valid onion address (56 letters and digits, with their check)");
    if (!s.via_tor && s.tor != TorRules{}) refuse(w + ".tor", "requires route = \"tor\"");
    if (s.linked_depth > 1 && s.read_linked.empty()) refuse(w + ".linked_depth", "requires read_linked");
    for (const auto& seed : s.seeds) {
        if (!s.ports.empty() && !port_allowed(s, seed.url)) refuse(w + ".ports", "leaves out the port of " + seed.url);
        const bool onion = ends_with(url_host(seed.url), ".onion");
        if (s.via_tor && !(onion ? s.tor.onion : s.tor.open_web))
            refuse(w + ".tor", std::string(onion ? "onion" : "open_web") + " is false, and " + seed.url + " needs it");
    }
}
