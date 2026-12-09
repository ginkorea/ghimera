#include "spec.hpp"

#define TOML_EXCEPTIONS 1
#include <set>
#include <sstream>

#include "../third_party/tomlplusplus/toml.hpp"
#include "html.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "util.hpp"

namespace ghn {

namespace {

[[noreturn]] void refuse(const std::string& where, const std::string& why) {
    throw SpecError(where.empty() ? why : where + ": " + why);
}

json::Value node_to_json(const toml::node& n) {
    if (auto t = n.as_table()) {
        json::Value out = json::Value::object();
        for (auto&& [k, v] : *t) out.members().emplace_back(std::string(k.str()), node_to_json(v));
        return out;
    }
    if (auto a = n.as_array()) {
        json::Value out = json::Value::array();
        for (auto&& v : *a) out.push(node_to_json(v));
        return out;
    }
    if (auto s = n.as_string()) return json::Value(s->get());
    if (auto i = n.as_integer()) return json::Value(static_cast<long long>(i->get()));
    if (auto f = n.as_floating_point()) return json::Value(f->get());
    if (auto b = n.as_boolean()) return json::Value(b->get());
    return json::Value("");  // dates and times: no spec field takes one; the field check refuses it
}

// Reads one model's fields from `raw`, refusing unknown keys (pydantic extra="forbid"),
// coercing as pydantic's lax mode does where it matters (an integer for a float field),
// and writes the defaulted dump into `out`.
class Model {
public:
    Model(const json::Value& raw, std::string where) : raw_(raw), where_(std::move(where)) {
        if (!raw.is_object()) refuse(where_, "is a table");
        out_ = json::Value::object();
    }
    const json::Value* get(const std::string& key) {
        used_.insert(key);
        return raw_.find(key);
    }
    std::string str(const std::string& key, const std::string& fallback, bool required = false) {
        const json::Value* v = get(key);
        if (!v) {
            if (required) refuse(where_ + "." + key, "is required");
            out_.set(key, fallback);
            return fallback;
        }
        if (!v->is_string()) refuse(where_ + "." + key, "is a string");
        out_.set(key, v->as_string());
        return v->as_string();
    }
    double flt(const std::string& key, double fallback, double low, bool low_inclusive, double high = 1e300) {
        const json::Value* v = get(key);
        double d = fallback;
        if (v) {
            if (!v->is_number() || v->is_bool()) refuse(where_ + "." + key, "is a number");
            d = v->as_number();
        }
        if (low_inclusive ? d < low : d <= low) refuse(where_ + "." + key, "is below its bound");
        if (d > high) refuse(where_ + "." + key, "is above its bound");
        out_.set(key, json::Value(d));
        return d;
    }
    long long integer(const std::string& key, long long fallback, long long low, long long high = (1LL << 62)) {
        const json::Value* v = get(key);
        long long n = fallback;
        if (v) {
            if (v->is_int()) n = v->as_int();
            else if (v->is_number() && v->as_number() == static_cast<double>(static_cast<long long>(v->as_number())))
                n = static_cast<long long>(v->as_number());
            else refuse(where_ + "." + key, "is a whole number");
        }
        if (n < low || n > high) refuse(where_ + "." + key, "is outside " + std::to_string(low) + ".." + std::to_string(high));
        out_.set(key, json::Value(n));
        return n;
    }
    bool boolean(const std::string& key, bool fallback) {
        const json::Value* v = get(key);
        bool b = fallback;
        if (v) {
            if (!v->is_bool()) refuse(where_ + "." + key, "is true or false");
            b = v->as_bool();
        }
        out_.set(key, json::Value(b));
        return b;
    }
    std::vector<std::string> strs(const std::string& key, bool keep_when_absent = true) {
        const json::Value* v = get(key);
        std::vector<std::string> values;
        json::Value arr = json::Value::array();
        if (v) {
            if (!v->is_array()) refuse(where_ + "." + key, "is a list of strings");
            for (const auto& item : v->as_array()) {
                if (!item.is_string()) refuse(where_ + "." + key, "is a list of strings");
                values.push_back(item.as_string());
                arr.push(item.as_string());
            }
        }
        if (v || keep_when_absent) out_.set(key, arr);
        return values;
    }
    std::vector<int> ints(const std::string& key, const std::vector<int>& fallback) {
        const json::Value* v = get(key);
        std::vector<int> values = fallback;
        if (v) {
            if (!v->is_array()) refuse(where_ + "." + key, "is a list of whole numbers");
            values.clear();
            for (const auto& item : v->as_array()) {
                if (!item.is_int()) refuse(where_ + "." + key, "is a list of whole numbers");
                values.push_back(static_cast<int>(item.as_int()));
            }
        }
        json::Value arr = json::Value::array();
        for (int n : values) arr.push(json::Value(n));
        out_.set(key, arr);
        return values;
    }
    std::string literal(const std::string& key, const std::string& fallback, const std::vector<std::string>& options,
                        bool required = false) {
        std::string value = str(key, fallback, required);
        for (const auto& o : options)
            if (o == value) return value;
        refuse(where_ + "." + key, "is one of " + join(options, ", "));
    }
    void put(const std::string& key, json::Value v) { out_.set(key, std::move(v)); }
    void finish() {
        for (const auto& m : raw_.members())
            if (!used_.count(m.first)) refuse(where_ + "." + m.first, "is not a field here (extra fields are refused)");
    }
    json::Value& out() { return out_; }
    const std::string& where() const { return where_; }

private:
    const json::Value& raw_;
    std::string where_;
    json::Value out_;
    std::set<std::string> used_;
};

const Regex& id_pattern() {
    static const Regex re("\\A[A-Za-z0-9][A-Za-z0-9._-]*\\Z");
    return re;
}

void check_patterns(const std::vector<std::string>& values, const std::string& where) {
    for (const auto& p : values) {
        try {
            check_pattern(p);
        } catch (const std::invalid_argument& e) {
            refuse(where, "pattern '" + p + "' " + e.what());
        }
    }
}

void check_selectors(const std::vector<std::string>& values, const std::string& where) {
    for (const auto& s : values) {
        std::string error = check_selector(s);
        if (!error.empty()) refuse(where, "selector '" + s + "': " + error);
    }
}

void check_zone(const std::string& zone, const std::string& where) {
    if (!zone_known(zone)) refuse(where, "unknown time zone '" + zone + "'");
}

void check_template(const std::string& value, const std::string& where) {
    // {name} placeholders over top-level fields; {{ and }} are literal braces.
    static const Regex name("\\A[^\\W\\d]\\w*\\Z");
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '{') {
            if (i + 1 < value.size() && value[i + 1] == '{') { ++i; continue; }
            size_t close = value.find('}', i);
            if (close == std::string::npos) refuse(where, "template '" + value + "': unmatched '{'");
            std::string field = value.substr(i + 1, close - i - 1);
            if (!name.search(field)) refuse(where, "template '" + value + "': write plain {field} placeholders");
            i = close;
        } else if (c == '}') {
            if (i + 1 < value.size() && value[i + 1] == '}') { ++i; continue; }
            refuse(where, "template '" + value + "': single '}'");
        }
    }
}

RecordsMapping read_records(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    RecordsMapping r;
    r.path = m.str("path", "");
    r.id = m.str("id", "", true);
    r.title = m.str("title", "", true);
    r.body = m.str("body", "");
    r.url = m.str("url", "");
    r.event_start = m.str("event_start", "");
    r.event_end = m.str("event_end", "");
    r.published = m.str("published", "");
    r.organiser = m.str("organiser", "");
    r.date_zone = m.str("date_zone", "");
    if (py_len(r.id) < 1) refuse(where + ".id", "is not empty");
    if (py_len(r.title) < 1) refuse(where + ".title", "is not empty");
    if (const json::Value* f = m.get("format")) {
        if (!f->is_string() || (f->as_string() != "json" && f->as_string() != "csv"))
            refuse(where + ".format", "is json or csv");
        r.format = f->as_string();
        m.put("format", r.format);
    }
    if (m.get("require")) {
        r.require = m.strs("require");
        r.has_require = true;
    }
    for (const auto& [field, value] : std::vector<std::pair<std::string, std::string>>{
             {"id", r.id}, {"title", r.title}, {"body", r.body}, {"url", r.url}})
        check_template(value, where + "." + field);
    static const Regex part("\\A[^\\W\\d]\\w*\\Z");
    if (!r.path.empty())
        for (std::string seg : split(r.path, '.')) {
            if (ends_with(seg, "[]")) seg = seg.substr(0, seg.size() - 2);
            if (!part.search(seg)) refuse(where + ".path", "is not dotted field names");
        }
    if (r.event_start.empty() && r.published.empty())
        refuse(where, "a records mapping names event_start, published, or both");
    if (r.format == "csv" && !r.path.empty()) refuse(where, "a CSV document is the list; it has no records path");
    if (!r.date_zone.empty()) check_zone(r.date_zone, where + ".date_zone");
    m.finish();
    out = m.out();
    return r;
}

Seed read_seed(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    Seed s;
    s.url = m.str("url", "", true);
    s.kind = m.literal("kind", "list", {"list", "feed", "item", "index", "records"});
    s.index_pointer_pattern = m.str("index_pointer_pattern", "");
    s.index_delimiter = m.str("index_delimiter", "\t");
    s.index_url_column = static_cast<int>(m.integer("index_url_column", 4, 0));
    s.index_window_minutes = static_cast<int>(m.integer("index_window_minutes", 0, 0, 1440));
    s.index_backfill_windows = static_cast<int>(m.integer("index_backfill_windows", 0, 0, 20000));
    s.index_files_per_run = static_cast<int>(m.integer("index_files_per_run", 4, 1, 200));
    static const Regex http("\\Ahttps?://[^/\\s]+");
    if (!http.search(s.url)) refuse(where + ".url", "seed '" + s.url + "' is not an absolute http(s) URL");
    if (const json::Value* r = m.get("records")) {
        json::Value rec_out;
        s.records = read_records(*r, where + ".records", rec_out);
        m.put("records", rec_out);
    }
    if (s.kind == "index") {
        if (s.index_pointer_pattern.empty()) refuse(where, "an index seed names index_pointer_pattern");
        check_patterns({s.index_pointer_pattern}, where + ".index_pointer_pattern");
    }
    if ((s.kind == "records") != s.records.has_value())
        refuse(where, "a records seed, and only a records seed, names its records mapping");
    m.finish();
    out = m.out();
    return s;
}

Site read_site(const json::Value& raw, const std::string& where, bool v2, json::Value& out) {
    Model m(raw, where);
    Site s;
    s.site_id = m.str("site_id", "", true);
    if (!id_pattern().search(s.site_id)) refuse(where + ".site_id", "'" + s.site_id + "' is not one path segment");
    std::string w = where + "[" + s.site_id + "]";
    if (!raw.find("hosts")) refuse(w + ".hosts", "is required");
    s.hosts = m.strs("hosts");
    {
        const json::Value* seeds = m.get("seeds");
        if (!seeds || !seeds->is_array() || seeds->as_array().empty()) refuse(w + ".seeds", "names at least one seed");
        json::Value arr = json::Value::array();
        int i = 0;
        for (const auto& seed : seeds->as_array()) {
            json::Value seed_out;
            s.seeds.push_back(read_seed(seed, w + ".seeds[" + std::to_string(i++) + "]", seed_out));
            arr.push(seed_out);
        }
        m.put("seeds", arr);
    }
    s.follow = m.strs("follow");
    s.stop = m.strs("stop");
    s.paginate = m.strs("paginate");
    s.paginate_order = m.literal("paginate_order", "ascending", {"ascending", "descending"});
    s.terms = m.strs("terms");
    s.max_pages_per_run = static_cast<int>(m.integer("max_pages_per_run", 3, 1, 200));
    s.backfill_pages_per_run = static_cast<int>(m.integer("backfill_pages_per_run", 0, 0, 200));
    s.max_items_per_run = static_cast<int>(m.integer("max_items_per_run", 60, 1, 5000));
    s.revisit_after_seconds = m.ints("revisit_after_seconds", {});
    s.item_id_pattern = m.str("item_id_pattern", "");
    {
        const json::Value* c = m.get("cookies");
        json::Value obj = json::Value::object();
        if (c) {
            if (!c->is_object()) refuse(w + ".cookies", "is a table of strings");
            for (const auto& [k, v] : c->members()) {
                if (!v.is_string()) refuse(w + ".cookies." + k, "is a string");
                s.cookies.emplace_back(k, v.as_string());
                obj.set(k, v.as_string());
            }
        }
        m.put("cookies", obj);
    }
    s.cookie_reason = m.str("cookie_reason", "");
    {
        const json::Value* r = m.get("robots");
        json::Value empty = json::Value::object();
        Model rm(r ? *r : empty, w + ".robots");
        s.robots.mode = rm.literal("mode", "honor", {"honor", "override"});
        s.robots.reason = rm.str("reason", "");
        s.robots.decided_by = rm.str("decided_by", "");
        if (s.robots.mode == "override" && (py_strip(s.robots.reason).empty() || py_strip(s.robots.decided_by).empty()))
            refuse(w + ".robots", "a robots override names its reason and who decided it");
        rm.finish();
        m.put("robots", rm.out());
    }
    {
        const json::Value* e = m.get("extraction");
        json::Value empty = json::Value::object();
        Model em(e ? *e : empty, w + ".extraction");
        Extraction& x = s.extraction;
        x.title = em.strs("title");
        x.published = em.strs("published");
        x.body = em.strs("body");
        x.author = em.strs("author");
        x.drop = em.strs("drop");
        x.title_strip = em.strs("title_strip");
        x.published_pattern = em.str("published_pattern", "");
        x.author_pattern = em.str("author_pattern", "");
        x.body_redact = em.strs("body_redact");
        x.redact_with = em.str("redact_with", "[redacted]");
        x.timezone = em.str("timezone", "UTC");
        x.language = em.str("language", "");
        x.min_body_chars = static_cast<int>(em.integer("min_body_chars", 0, 0));
        for (const auto* list : {&x.title, &x.published, &x.body, &x.author, &x.drop})
            check_selectors(*list, w + ".extraction");
        check_patterns(x.title_strip, w + ".extraction");
        check_patterns(x.body_redact, w + ".extraction");
        if (!x.published_pattern.empty()) check_patterns({x.published_pattern}, w + ".extraction.published_pattern");
        if (!x.author_pattern.empty()) check_patterns({x.author_pattern}, w + ".extraction.author_pattern");
        check_zone(x.timezone, w + ".extraction.timezone");
        em.finish();
        m.put("extraction", em.out());
    }
    s.item_kind = m.str("item_kind", "article");
    if (const json::Value* g = m.get("grounding")) {
        Model gm(*g, w + ".grounding");
        Grounding gr;
        gr.query = gm.str("query", "", true);
        size_t len = py_len(gr.query);
        if (len < 3 || len > 300) refuse(w + ".grounding.query", "is 3 to 300 characters");
        gr.max_hosts = static_cast<int>(gm.integer("max_hosts", 3, 1, 10));
        gr.max_pages = static_cast<int>(gm.integer("max_pages", 6, 1, 30));
        gr.results = static_cast<int>(gm.integer("results", 8, 1, 20));
        gm.finish();
        s.grounding = gr;
        m.put("grounding", gm.out());
    }
    // watch/2 additions; absent, they are left out of the canonical form.
    if (const json::Value* c = m.get("conversation")) {
        if (!v2) refuse(w + ".conversation", "is a ghimera.watch/2 field (set schema = \"ghimera.watch/2\")");
        Model cm(*c, w + ".conversation");
        ConversationRecipe cr;
        cr.dialect = cm.literal("dialect", "", {"5ch", "ptt"}, true);
        cr.post_items = cm.literal("post_items", "new", {"new", "none"});
        cr.max_posts = static_cast<int>(cm.integer("max_posts", 1000, 1, 20000));
        cr.incremental = cm.boolean("incremental", true);
        cm.finish();
        s.conversation = cr;
        m.put("conversation", cm.out());
    }
    if (const json::Value* t = m.get("terms_decision")) {
        if (!v2) refuse(w + ".terms_decision", "is a ghimera.watch/2 field (set schema = \"ghimera.watch/2\")");
        if (!t->is_string() || t->as_string().empty()) refuse(w + ".terms_decision", "names a decision id");
        s.terms_decision = t->as_string();
        m.put("terms_decision", s.terms_decision);
    }
    // validators
    check_patterns(s.follow, w + ".follow");
    check_patterns(s.stop, w + ".stop");
    check_patterns(s.paginate, w + ".paginate");
    static const Regex host("\\A[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)+\\Z");
    for (const auto& h : s.hosts) {
        std::string bare = starts_with(h, ".") ? h.substr(1) : h;
        if (!host.search(bare)) refuse(w + ".hosts", "host '" + h + "' is not a lower-case host name (or .domain)");
    }
    for (size_t i = 0; i < s.revisit_after_seconds.size(); ++i) {
        if (s.revisit_after_seconds[i] <= 0 || (i && s.revisit_after_seconds[i] <= s.revisit_after_seconds[i - 1]))
            refuse(w + ".revisit_after_seconds", "must be positive and increasing");
    }
    if (!s.item_id_pattern.empty()) {
        check_patterns({s.item_id_pattern}, w + ".item_id_pattern");
        Regex re(s.item_id_pattern);
        if (!re.has_group("id")) refuse(w + ".item_id_pattern", "has a named group 'id'");
    }
    if (!s.cookies.empty() && py_strip(s.cookie_reason).empty())
        refuse(w, "a site that sends cookies says why (cookie_reason)");
    bool needs_follow = false;
    for (const auto& seed : s.seeds)
        if (seed.kind != "item" && seed.kind != "records") needs_follow = true;
    if (needs_follow && s.follow.empty()) refuse(w, "a site with list, feed or index seeds names follow patterns");
    m.finish();
    out = m.out();
    return s;
}

}  // namespace

bool Site::allows(const std::string& host) const {
    for (const auto& allowed : hosts) {
        if (starts_with(allowed, ".")) {
            if (host == allowed.substr(1) || ends_with(host, allowed)) return true;
        } else if (host == allowed) {
            return true;
        }
    }
    return false;
}

json::Value toml_to_json(const std::string& toml_text) {
    try {
        toml::table t = toml::parse(toml_text);
        return node_to_json(t);
    } catch (const toml::parse_error& e) {
        throw SpecError(std::string("TOML does not parse: ") + std::string(e.description()));
    }
}

std::string canonical_bytes(const json::Value& canonical) {
    json::DumpOptions o;
    o.sort_keys = true;
    return json::dump(canonical, o);
}

Spec spec_from_value(const json::Value& raw, const std::string& path) {
    Model m(raw, "spec");
    Spec spec;
    spec.path = path;
    spec.schema = m.literal("schema", "", {"ghimera.watch/1", "ghimera.watch/2"}, true);
    bool v2 = spec.schema == "ghimera.watch/2";
    spec.watch_id = m.str("watch_id", "", true);
    if (!id_pattern().search(spec.watch_id)) refuse("spec.watch_id", "'" + spec.watch_id + "' is not one path segment");
    spec.title = m.str("title", "", true);
    spec.record_source = m.str("record_source", "", true);
    static const Regex source("\\A[a-z][a-z0-9_]{0,40}\\Z");
    if (!source.search(spec.record_source)) refuse("spec.record_source", "is not [a-z][a-z0-9_]{0,40}");
    spec.schedule = m.str("schedule", "", true);
    try {
        Cron::parse(spec.schedule);
    } catch (const std::invalid_argument& e) {
        refuse("spec.schedule", e.what());
    }
    spec.schedule_timezone = m.str("schedule_timezone", "UTC");
    check_zone(spec.schedule_timezone, "spec.schedule_timezone");
    {
        const json::Value* sites = m.get("sites");
        if (!sites || !sites->is_array() || sites->as_array().empty()) refuse("spec.sites", "names at least one site");
        json::Value arr = json::Value::array();
        std::set<std::string> ids;
        int i = 0;
        for (const auto& site : sites->as_array()) {
            json::Value site_out;
            spec.sites.push_back(read_site(site, "sites[" + std::to_string(i++) + "]", v2, site_out));
            if (!ids.insert(spec.sites.back().site_id).second) refuse("spec.sites", "site_id values repeat");
            arr.push(site_out);
        }
        m.put("sites", arr);
    }
    {
        const json::Value* p = m.get("pace");
        json::Value empty = json::Value::object();
        Model pm(p ? *p : empty, "pace");
        Pace& pace = spec.pace;
        pace.min_delay = pm.flt("min_delay_seconds", 4.0, 1.0, true);
        pace.max_delay = pm.flt("max_delay_seconds", 9.0, 1.0, true);
        pace.hourly_cap = static_cast<int>(pm.integer("hourly_cap", 240, 1));
        pace.backoff = pm.flt("backoff_seconds", 60.0, 0.0, false);
        pace.backoff_max = pm.flt("backoff_max_seconds", 1800.0, 0.0, false);
        pace.throttle_statuses = pm.ints("throttle_statuses", {429, 503});
        pace.respect_retry_after = pm.boolean("respect_retry_after", true);
        pace.max_retries = static_cast<int>(pm.integer("max_retries", 2, 0, 5));
        pace.blocked_retry = pm.flt("blocked_retry_seconds", 21600.0, 60.0, true);
        if (pace.max_delay < pace.min_delay) refuse("pace", "max_delay_seconds is below min_delay_seconds");
        if (pace.backoff_max < pace.backoff) refuse("pace", "backoff_max_seconds is below backoff_seconds");
        pm.finish();
        m.put("pace", pm.out());
    }
    spec.impersonation_profile = m.str("impersonation_profile", "chrome145");
    spec.accept_language = m.str("accept_language", "");
    spec.timeout_seconds = m.flt("timeout_seconds", 40.0, 0.0, false, 600.0);
    spec.max_body_bytes = m.integer("max_body_bytes", 16LL * 1024 * 1024, 1024);
    spec.max_redirects = static_cast<int>(m.integer("max_redirects", 5, 0, 20));
    m.finish();
    spec.canonical_value = m.out();
    spec.digest = sha256_hex(canonical_bytes(spec.canonical_value));
    return spec;
}

Spec load_spec_toml(const std::string& toml_text, const std::string& path) {
    return spec_from_value(toml_to_json(toml_text), path);
}

Spec load_spec_file(const std::string& path, size_t max_bytes) {
    std::string text = read_file(path);
    if (text.size() > max_bytes)
        throw SpecError("watch spec " + path + " is " + std::to_string(text.size()) + " bytes, over " +
                        std::to_string(max_bytes));
    return load_spec_toml(text, path);
}

}  // namespace ghn
