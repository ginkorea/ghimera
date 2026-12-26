#include "extraction_review.hpp"

#include <algorithm>
#include <set>

#include "html.hpp"
#include "record_json.hpp"
#include "strict.hpp"
#include "url.hpp"

namespace ghn::profiles {
namespace {
using ai::fields;
using strict::refuse;

const Site& definition(const Catalog& catalog, const std::string& id) {
    for (const auto& [_, plan] : catalog.plans)
        for (const auto& site : plan.spec.sites)
            if (site.site_id == id) return site;
    refuse("profiles repair", "site must be referenced by a profile");
}

struct Observation {
    std::string reason, digest;
    size_t length;
};

Observation observe(const Site& site, const Value& sample) {
    const auto html = sample.str("html");
    const auto read =
        extract_item(html, sample.str("content_type", "text/html"), sample.str("url"), "", "", site.extraction);
    const auto body = collapse(read.body);
    std::string reason = "matched";
    if (body.empty())
        reason = "empty";
    else if (std::ranges::find(read.missed, "body") != read.missed.end())
        reason = "selector_missed";
    else if (body.find(collapse(sample.str("contains"))) == std::string::npos)
        reason = "misplaced";
    else if (!sample.str("excludes").empty() && body.find(collapse(sample.str("excludes"))) != std::string::npos)
        reason = "unrelated_content";
    return {reason, sha256_hex(body), py_len(body)};
}

std::vector<Observation> replay(const Site& site, const Value& samples) {
    std::vector<Observation> result;
    std::map<std::string, std::set<std::string>> expected;
    for (const auto& sample : samples.as_array()) {
        auto current = observe(site, sample);
        expected[current.digest].insert(collapse(sample.str("contains")));
        result.push_back(std::move(current));
    }
    for (auto& item : result)
        if (item.length && expected.at(item.digest).size() > 1) item.reason = "repeated_body";
    return result;
}
}  // namespace

Value review_extraction(const Value& input, const std::string& id, const Value& samples, const std::string& selector) {
    const auto before = compile(input);
    const auto& original = definition(before, id);
    if (!samples.is_array() || samples.size() < 2 || samples.size() > 32)
        refuse("profiles repair", "provide 2 to 32 retained HTML samples including a known good page");
    bool good = false, failed = false;
    for (const auto& sample : samples.as_array()) {
        if (!sample.is_object() || !is_authored_http_url(sample.str("url")) ||
            !original.allows(url_host(sample.str("url"))) || sample.str("html").empty() ||
            collapse(sample.str("contains")).empty() ||
            (sample.str("role") != "good" && sample.str("role") != "failed"))
            refuse("profiles repair", "each sample needs a site url, html, expected contains and role good or failed");
        good |= sample.str("role") == "good";
        failed |= sample.str("role") == "failed";
    }
    if (!good || !failed) refuse("profiles repair", "include both good and failed samples");
    const auto prior = replay(original, samples);
    std::vector<std::string> proposals{"article",       "main",        "[itemprop='articleBody']", "[role='main']",
                                       ".article-body", ".story-body", ".entry-content",           ".post-content"};
    if (!selector.empty()) proposals = {selector};
    Value best;
    long long best_score = -1000;
    for (const auto& proposal : proposals) {
        auto selectors = original.extraction.body;
        std::erase(selectors, proposal);
        selectors.insert(selectors.begin(), proposal);
        auto draft = input;
        auto& site = *draft.find("sites")->find(id);
        if (!site.has("extraction")) site.set("extraction", Value::object());
        site.find("extraction")->set("body", ai::strings(selectors));
        const auto after = compile(draft);
        const auto next = replay(definition(after, id), samples);
        long long recovered = 0, regressions = 0, remaining = 0;
        auto comparison = Value::array();
        for (size_t i = 0; i < prior.size(); ++i) {
            const auto& sample = samples.as_array()[i];
            const auto& old = prior[i];
            const auto& current = next[i];
            const bool control = sample.str("role") == "good";
            const bool changed = current.digest != old.digest;
            const bool regression = (control && (old.reason != "matched" || changed)) ||
                                    (old.reason == "matched" && current.reason != "matched");
            if (regression) ++regressions;
            if (!control && old.reason != "matched" && current.reason == "matched") ++recovered;
            if (current.reason != "matched") ++remaining;
            comparison.push(fields({{"candidate_sha256", sha256_hex(url_defrag(sample.str("url")))},
                                    {"source_sha256", sha256_hex(sample.str("html"))},
                                    {"role", sample.str("role")},
                                    {"before", old.reason},
                                    {"after", current.reason},
                                    {"before_chars", old.length},
                                    {"after_chars", current.length},
                                    {"changed", changed},
                                    {"regression", regression}}));
        }
        const long long score = recovered - regressions * 100 - remaining;
        if (score <= best_score) continue;
        best_score = score;
        const bool accepted = !regressions && !remaining && recovered > 0;
        best = fields({{"schema", "ghimera.extraction-review/1"},
                       {"site", id},
                       {"field", "body"},
                       {"eligible_for_review", accepted},
                       {"before_revision", before.revision},
                       {"after_revision", after.revision},
                       {"recovered", recovered},
                       {"regressions", regressions},
                       {"remaining", remaining},
                       {"before_selectors", ai::strings(original.extraction.body)},
                       {"preview_selectors", ai::strings(selectors)},
                       {"profile_changes", changes(before, after)},
                       {"samples", comparison}});
        if (accepted) {
            best.set("patch", fields({{"body", ai::strings(selectors)}}));
            break;
        }
    }
    return best;
}
}  // namespace ghn::profiles
