// Policy, enforced in one place for every source (plan §2b, D2-D4):
//  * robots.txt per RFC 9309 (longest match, allow wins ties, * and $), the Content-Signal kept;
//  * the deployment's decisions file: a terms decision per host ("no decision, no fetch"),
//    the robots posture (rude mode by default under a recorded owner decision), the UA posture.
// One ghimera.decisions/1 file replaces terms-decisions.toml, robots-decision.toml and the
// forum terms matrix; the loader also reads those files as they are today.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

class RobotsRules {
public:
    static RobotsRules parse(const std::string& text, const std::string& agent = "ghimera");
    static RobotsRules allow_all();
    static RobotsRules deny_all();
    bool allowed(const std::string& url) const;
    const std::string& content_signal() const { return content_signal_; }
    double crawl_delay() const { return crawl_delay_; }  // seconds, 0 when the site names none; Request-rate counts too

private:
    struct Rule {
        bool allow;
        std::string pattern;
    };
    std::vector<Rule> rules_;
    bool deny_all_ = false;
    double crawl_delay_ = 0;
    std::string content_signal_;
};

// The Content-Signal of the "User-agent: *" group, verbatim (ghimera.watch._content_signal).
std::string content_signal_of(const std::string& robots_text);

struct RobotsDecision {  // ghimera.watch-robots/1, a deployment's recorded owner decision
    std::string decision_id, decided_by, reason;
    std::vector<std::string> rulings;
    std::string ledger_reason() const { return "robots_override:" + decision_id + ":" + decided_by + ":" + reason; }
    // The /1 provenance form: robots_override:<decision>:<decided_by-slug>
    std::string provenance_label() const;
};

// The label of an override a watch file records for one site ([sites.robots]) with no deployment decision.
std::string recipe_override_label(const std::string& decided_by);
bool is_recipe_override(const std::string& label);

struct TermsDecision {
    std::string id;
    std::vector<std::string> sources;  // record sources it covers ("*" = any)
    std::vector<std::string> hosts;    // exact, "*.example.org" or ".example.org"
    std::string decision;              // collect | refuse
    std::string robots;                // default | obey | owner_override | api_terms
    std::string robots_override_decision;
    double max_rate = 0;               // requests per second ceiling; 0 = the spec's pace
    std::string ua = "impersonate";    // impersonate | declared
    std::string basis, decided_by, decided_at;
    bool covers_host(const std::string& host) const;
    bool covers_source(const std::string& source) const;
};

struct Gate {
    bool ok = false;
    std::string code;         // terms_undecided | terms_refused
    std::string detail;
    const TermsDecision* decision = nullptr;
    bool robots_override = false;  // rude mode applies to this host
    bool api_terms = false;
    std::string override_label;    // provenance robots label when a rule is overridden
    std::string override_reason;   // the full ledger reason
    double crawl_delay = 0;        // the site's own wait between requests, when the recipe obeys it
};

class Decisions {
public:
    // Reads ghimera.decisions/1, ghimera.terms-decisions/1 or ghimera.watch-robots/1 TOML.
    void load_file(const std::string& path);
    void load_toml(const std::string& text, const std::string& origin = "");
    // The gate for one fetch: is `host` collected for `source`, and under what robots posture?
    Gate gate(const std::string& source, const std::string& host, const std::string& named_decision = "") const;
    const std::optional<RobotsDecision>& robots() const { return robots_; }
    const std::vector<TermsDecision>& decisions() const { return decisions_; }
    const TermsDecision* find(const std::string& id) const;
    bool empty() const { return decisions_.empty() && !robots_; }

private:
    std::vector<TermsDecision> decisions_;
    std::optional<RobotsDecision> robots_;
};

}  // namespace ghn
