#include "policy.hpp"

#include <algorithm>
#include <stdexcept>

#include "rx.hpp"
#include "spec.hpp"
#include "url.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {

namespace {

// RFC 9309 path matching: '*' any run, '$' at the end anchors.
bool pattern_matches(const std::string& pattern, const std::string& path) {
    bool anchored = !pattern.empty() && pattern.back() == '$';
    std::string p = anchored ? pattern.substr(0, pattern.size() - 1) : pattern;
    // iterative wildcard match on prefixes
    std::vector<std::string> pieces = split(p, '*');
    size_t pos = 0;
    for (size_t k = 0; k < pieces.size(); ++k) {
        const std::string& piece = pieces[k];
        if (k == 0) {
            if (path.compare(0, piece.size(), piece) != 0) return false;
            pos = piece.size();
            continue;
        }
        if (k + 1 == pieces.size() && anchored) {
            if (path.size() < pos + piece.size()) return false;
            return path.compare(path.size() - piece.size(), piece.size(), piece) == 0;
        }
        size_t found = path.find(piece, pos);
        if (found == std::string::npos) return false;
        pos = found + piece.size();
    }
    return !anchored || pos == path.size();
}

std::string target_of(const std::string& url) {
    Url u = url_split(url);
    std::string path = u.path.empty() ? "/" : u.path;
    if (u.has_query) path += "?" + u.query;
    return path;
}

}  // namespace

std::string content_signal_of(const std::string& text) {
    std::vector<std::string> agents;
    bool in_rules = false;
    for (const auto& raw : py_splitlines(text)) {
        std::string line = py_strip(raw.substr(0, raw.find('#')));
        size_t colon = line.find(':');
        if (line.empty() || colon == std::string::npos) continue;
        std::string name = ascii_lower(py_strip(line.substr(0, colon)));
        std::string value = py_strip(line.substr(colon + 1));
        if (name == "user-agent") {
            if (in_rules) {
                agents.clear();
                in_rules = false;
            }
            agents.push_back(value);
        } else {
            in_rules = true;
            if (name == "content-signal" && std::find(agents.begin(), agents.end(), "*") != agents.end()) return value;
        }
    }
    return "";
}

RobotsRules RobotsRules::allow_all() { return RobotsRules{}; }

RobotsRules RobotsRules::deny_all() {
    RobotsRules r;
    r.deny_all_ = true;
    return r;
}

RobotsRules RobotsRules::parse(const std::string& text, const std::string& agent) {
    struct Group {
        std::vector<std::string> agents;
        std::vector<Rule> rules;
        double crawl_delay = 0;
    };
    std::vector<Group> groups;
    bool in_rules = true;
    for (const auto& raw : py_splitlines(text)) {
        std::string line = py_strip(raw.substr(0, raw.find('#')));
        size_t colon = line.find(':');
        if (line.empty() || colon == std::string::npos) continue;
        std::string name = ascii_lower(py_strip(line.substr(0, colon)));
        std::string value = py_strip(line.substr(colon + 1));
        if (name == "user-agent") {
            if (in_rules || groups.empty()) {
                groups.emplace_back();
                in_rules = false;
            }
            groups.back().agents.push_back(ascii_lower(value));
        } else if (name == "allow" || name == "disallow") {
            in_rules = true;
            if (groups.empty()) continue;
            if (name == "disallow" && value.empty()) continue;  // "Disallow:" allows everything
            groups.back().rules.push_back(Rule{name == "allow", value});
        } else {
            in_rules = true;
            if (name == "crawl-delay" && !groups.empty()) {
                static const Regex seconds(R"(\A[0-9]{1,6}(?:\.[0-9]{1,3})?\z)");
                if (seconds.search(value)) groups.back().crawl_delay = std::max(groups.back().crawl_delay, std::stod(value));
            }
            if (name == "request-rate" && !groups.empty()) {  // pages/period, as 1/10, 2/5m or 1/1h, and perhaps hours of the day
                static const Regex rate(R"(\A([0-9]{1,6})/([0-9]{1,6})([smhdSMHD]?)(?:\s.*)?\z)");
                if (const auto match = rate.search(value); match && std::stod(match->group(1)) > 0) {
                    const auto unit = ascii_lower(match->group(3));
                    const double period = std::stod(match->group(2)) * (unit == "m" ? 60 : unit == "h" ? 3600 : unit == "d" ? 86400 : 1);
                    groups.back().crawl_delay = std::max(groups.back().crawl_delay, period / std::stod(match->group(1)));
                }
            }
        }
    }
    // The group naming this agent (longest matching token), else "*"; same-name groups merge.
    std::string me = ascii_lower(agent);
    size_t best_len = 0;
    for (const auto& g : groups)
        for (const auto& a : g.agents)
            if (a != "*" && !a.empty() && me.find(a) != std::string::npos) best_len = std::max(best_len, a.size());
    RobotsRules out;
    out.content_signal_ = content_signal_of(text);
    for (const auto& g : groups) {
        bool take = false;
        for (const auto& a : g.agents) {
            if (best_len ? (a != "*" && a.size() == best_len && me.find(a) != std::string::npos) : a == "*") take = true;
        }
        if (take) {
            out.rules_.insert(out.rules_.end(), g.rules.begin(), g.rules.end());
            out.crawl_delay_ = std::max(out.crawl_delay_, g.crawl_delay);
        }
    }
    return out;
}

bool RobotsRules::allowed(const std::string& url) const {
    if (deny_all_) return false;
    std::string path = target_of(url);
    if (path == "/robots.txt") return true;
    int best = -1;
    bool verdict = true;
    for (const auto& r : rules_) {
        if (!pattern_matches(r.pattern, path)) continue;
        int len = static_cast<int>(r.pattern.size());
        if (len > best || (len == best && r.allow)) {
            best = len;
            verdict = r.allow;
        }
    }
    return verdict;
}

std::string RobotsDecision::provenance_label() const {
    // decided_by as the /1 pattern wants it: [a-z][a-z0-9_-]{0,63}
    std::string slug;
    for (char c : ascii_lower(decided_by)) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') slug += c;
        else if (!slug.empty() && slug.back() != '-') slug += '-';
    }
    while (!slug.empty() && (slug.back() == '-')) slug.pop_back();
    while (!slug.empty() && !(slug[0] >= 'a' && slug[0] <= 'z')) slug.erase(0, 1);
    if (slug.empty()) slug = "owner";
    return "robots_override:" + decision_id + ":" + slug.substr(0, 64);
}

std::string recipe_override_label(const std::string& decided_by) {
    RobotsDecision recipe;
    recipe.decision_id = "recipe";
    recipe.decided_by = decided_by;
    return recipe.provenance_label();
}

bool is_recipe_override(const std::string& label) { return starts_with(label, "robots_override:recipe:"); }

bool TermsDecision::covers_host(const std::string& host) const {
    for (const auto& h : hosts) {
        if (starts_with(h, "*.")) {
            std::string domain = h.substr(1);  // ".example.org"
            if (ends_with(host, domain)) return true;
        } else if (starts_with(h, ".")) {
            if (host == h.substr(1) || ends_with(host, h)) return true;
        } else if (host == h) {
            return true;
        }
    }
    return false;
}

bool TermsDecision::covers_source(const std::string& source) const {
    for (const auto& s : sources)
        if (s == "*" || s == source) return true;
    return false;
}

const TermsDecision* Decisions::find(const std::string& id) const {
    for (const auto& d : decisions_)
        if (d.id == id) return &d;
    return nullptr;
}

void Decisions::load_file(const std::string& path) { load_toml(read_file(path), path); }

void Decisions::load_toml(const std::string& text, const std::string& origin) {
    json::Value raw = toml_to_json(text);
    std::string schema = raw.str("schema");
    auto read_robots = [&](const json::Value& r) {
        if (r.str("mode") != "recorded_override")
            throw std::runtime_error(origin + ": a robots decision's mode is recorded_override");
        RobotsDecision d;
        d.decision_id = r.str("decision_id");
        d.decided_by = r.str("decided_by");
        d.reason = r.str("reason");
        if (const json::Value* rs = r.find("rulings"))
            for (const auto& one : rs->as_array()) d.rulings.push_back(one.as_string());
        if (py_strip(d.decision_id).empty() || py_strip(d.decided_by).empty() || py_strip(d.reason).empty() || d.rulings.empty())
            throw std::runtime_error(origin + ": a robots decision names its id, who decided, why and the rulings");
        robots_ = d;
    };
    if (schema == "ghimera.watch-robots/1") {
        read_robots(raw);
        return;
    }
    if (schema != "ghimera.decisions/1" && schema != format_name("terms-decisions/1"))
        throw std::runtime_error(origin + ": schema is ghimera.decisions/1, " + format_name("terms-decisions/1") + " or ghimera.watch-robots/1");
    if (const json::Value* r = raw.find("robots")) read_robots(*r);
    if (const json::Value* list = raw.find("decision")) {
        for (const auto& d : list->as_array()) {
            TermsDecision t;
            t.id = d.str("id");
            if (const json::Value* s = d.find("sources"))
                for (const auto& one : s->as_array()) t.sources.push_back(one.as_string());
            if (d.has("source")) t.sources.push_back(d.str("source"));
            if (const json::Value* h = d.find("hosts"))
                for (const auto& one : h->as_array()) t.hosts.push_back(ascii_lower(one.as_string()));
            t.decision = d.str("decision");
            t.robots = d.str("robots", "default");
            t.robots_override_decision = d.str("robots_override_decision");
            if (const json::Value* m = d.find("max_rate")) t.max_rate = m->as_number();
            t.ua = d.str("ua", "impersonate");
            t.basis = d.str("basis");
            t.decided_by = d.str("decided_by");
            t.decided_at = d.str("decided_at");
            if (t.id.empty() || t.hosts.empty() || t.sources.empty())
                throw std::runtime_error(origin + ": a decision names its id, source(s) and hosts");
            if (t.decision != "collect" && t.decision != "refuse")
                throw std::runtime_error(origin + ": decision " + t.id + " is collect or refuse");
            if (t.robots != "default" && t.robots != "obey" && t.robots != "owner_override" && t.robots != "api_terms")
                throw std::runtime_error(origin + ": decision " + t.id + " robots is default, obey, owner_override or api_terms");
            if (t.robots == "owner_override" && t.robots_override_decision.empty())
                throw std::runtime_error(origin + ": decision " + t.id + " overrides robots only under a named owner decision");
            if (t.ua != "impersonate" && t.ua != "declared")
                throw std::runtime_error(origin + ": decision " + t.id + " ua is impersonate or declared");
            if (find(t.id)) throw std::runtime_error(origin + ": decision id " + t.id + " repeats");
            decisions_.push_back(t);
        }
    }
}

Gate Decisions::gate(const std::string& source, const std::string& host, const std::string& named) const {
    Gate g;
    // A refuse decision covering the host wins over any collect.
    for (const auto& d : decisions_) {
        if (d.decision == "refuse" && d.covers_source(source) && d.covers_host(host)) {
            g.code = "terms_refused";
            g.detail = "decision " + d.id + " refuses " + host;
            return g;
        }
    }
    const TermsDecision* chosen = nullptr;
    if (!named.empty()) {
        chosen = find(named);
        if (!chosen || !chosen->covers_host(host) || !chosen->covers_source(source)) {
            g.code = "terms_undecided";
            g.detail = "the site names decision " + named + ", which does not cover " + source + " on " + host;
            return g;
        }
    } else {
        for (const auto& d : decisions_)
            if (d.decision == "collect" && d.covers_source(source) && d.covers_host(host)) { chosen = &d; break; }
    }
    if (!chosen) {
        g.code = "terms_undecided";
        g.detail = "no recorded terms decision covers " + source + " on " + host;
        return g;
    }
    g.ok = true;
    g.decision = chosen;
    if (chosen->robots == "api_terms") {
        g.api_terms = true;
    } else if (chosen->robots == "owner_override") {
        g.robots_override = true;
        RobotsDecision rd;
        rd.decision_id = chosen->robots_override_decision;
        rd.decided_by = robots_ ? robots_->decided_by : "owner";
        g.override_label = rd.provenance_label();
        g.override_reason = "robots_override:" + rd.decision_id + ":" + rd.decided_by + ":" + chosen->basis;
    } else if (chosen->robots == "default" && robots_) {
        g.robots_override = true;
        g.override_label = robots_->provenance_label();
        g.override_reason = robots_->ledger_reason();
    }
    return g;
}

}  // namespace ghn
