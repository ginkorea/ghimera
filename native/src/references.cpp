#include "references.hpp"

#include <algorithm>

#include "record_json.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {

using strict::refuse;

namespace {

bool lists(const json::Value& research, const char* key, const std::string& host) {
    const auto* hosts = research.is_object() ? research.find(key) : nullptr;
    return hosts && std::any_of(hosts->as_array().begin(), hosts->as_array().end(), [&](const auto& one) { return one.as_string() == host; });
}

// Fills "{title}" and "{url}"; "{{" and "}}" are braces. Without values it only checks the template.
std::string filled(const std::string& pattern, const std::string& title, const std::string& url, std::set<std::string>* names = nullptr) {
    std::string out;
    for (size_t i = 0; i < pattern.size(); ++i) {
        const auto twice = i + 1 < pattern.size() && pattern[i + 1] == pattern[i];
        if (pattern[i] == '{' && !twice) {
            const auto end = pattern.find('}', i);
            const auto name = end == std::string::npos ? "" : pattern.substr(i + 1, end - i - 1);
            if (name != "title" && name != "url") throw std::invalid_argument("uses only {title} and {url}");
            if (names) names->insert(name);
            out += name == "title" ? title : url;
            i = end;
        } else {
            if (pattern[i] == '}' && !twice) throw std::invalid_argument("uses only {title} and {url}");
            if (pattern[i] == '{' || pattern[i] == '}') ++i;
            out += pattern[i];
        }
    }
    return out;
}

}  // namespace

ReferenceRules read_references(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    ReferenceRules r;
    m.literal("schema", "", {"chimera.references/1"}, true);
    const auto flag = [&](const char* key) {
        if (!m.get(key)) refuse(where + "." + key, "is required");
        return m.boolean(key, false);
    };
    const auto count = [&](const char* key) {
        if (!m.get(key)) refuse(where + "." + key, "is required");
        return m.integer(key, 0, 1);
    };
    r.follow_documents = flag("follow_document_references");
    r.discover_cited_by = flag("discover_cited_by");
    r.observed_public = m.literal("outside_scope", "", {"refuse", "observed_public"}, true) == "observed_public";
    if (!m.get("denied_hosts")) refuse(where + ".denied_hosts", "is required");
    r.denied_hosts = m.strs("denied_hosts");
    for (const auto& host : r.denied_hosts) {
        Scope one{{host}, {"text/html"}};
        try { one.check(); } catch (const std::invalid_argument& e) { refuse(where + ".denied_hosts", e.what()); }
    }
    r.max_hops = m.integer("max_hops", 1, 1);
    r.max_parents = count("max_parents");
    r.max_candidates_per_parent = count("max_candidates_per_parent");
    r.max_queued_per_run = count("max_queued_per_run");
    r.max_extra_hosts = count("max_extra_hosts");
    r.cited_by_query_template = m.str("cited_by_query_template", "", true);
    r.max_query_title_chars = count("max_query_title_chars");
    m.finish();
    std::set<std::string> names;
    try {
        filled(r.cited_by_query_template, "", "", &names);
    } catch (const std::invalid_argument& e) {
        refuse(where + ".cited_by_query_template", e.what());
    }
    if (names.size() != 2) refuse(where + ".cited_by_query_template", "holds both {title} and {url}");
    return r;
}

std::string cited_by_query(const ReferenceRules& rules, const KeptPage& page) {
    return filled(rules.cited_by_query_template, py_prefix(page.title, static_cast<size_t>(rules.max_query_title_chars)), page.url);
}

std::string reference_url(const std::string& base, const std::string& written) {
    const auto target = url_defrag(url_join(base, written));
    const auto parts = url_split(target);
    const bool plain = std::none_of(target.begin(), target.end(), [](unsigned char c) { return c < 33; });
    if (!plain || !is_http_url(target) || parts.hostname().empty() || parts.netloc.find('@') != std::string::npos) return "";
    const auto port = parts.port();
    return port == -1 || (port >= 1 && port <= 65535) ? target : "";
}

json::Value reference_source(const KeptPage& page) { return fields({{"url", page.url}, {"sha256", page.sha256}, {"text_sha256", sha256_hex(page.text)}}); }

bool ReferenceBook::claim_query(const KeptPage& page) {
    const Page key{page.url, page.sha256};
    if (!rules_ || !rules_->discover_cited_by || queries_.count(key) || (!parents_.count(key) && static_cast<long long>(parents_.size()) >= rules_->max_parents)) return false;
    queries_.insert(key);
    parents_.insert(key);
    return true;
}

std::optional<Scope> ReferenceBook::consider(const KeptPage& page, const json::Value& reference, double score, const Scope& scope, long long hops,
                                             const std::set<std::string>& visited, StepLog& log, const std::optional<std::string>& origin) {
    if (!rules_) return std::nullopt;
    const Page key{page.url, page.sha256};
    const auto target = reference.str("target_url");
    std::optional<Scope> chosen;
    std::string outcome = "queued";
    if (!(reference.str("schema") == "chimera.document-reference/1" ? rules_->follow_documents : rules_->discover_cited_by)) outcome = "disabled";
    else if (hops >= rules_->max_hops) outcome = "hop_limit";
    else if (score < min_link_score_) outcome = "below_score";
    else if (visited.count(target) || queued_.count(target)) outcome = "already_seen";
    else if (static_cast<long long>(queued_.size()) >= rules_->max_queued_per_run || queued_by_parent_[key] >= rules_->max_candidates_per_parent ||
             (!parents_.count(key) && static_cast<long long>(parents_.size()) >= rules_->max_parents)) outcome = "budget_limit";
    else if (!(chosen = scope_for(target, scope))) outcome = "out_of_scope";
    else {
        parents_.insert(key);
        queued_.insert(target);
        ++queued_by_parent_[key];
    }
    log.append(step("reference", "observed_source_reference:" + outcome,
                    {{"url", target}, {"reference", fields({{"schema", "chimera.reference-decision/1"}, {"source", reference_source(page)}, {"reference", reference}, {"parent_hops", hops},
                                                            {"origin_url", origin ? json::Value(*origin) : json::Value()}, {"score", score}, {"outcome", outcome}})}}));
    return chosen;
}

std::optional<Scope> ReferenceBook::scope_for(const std::string& url, const Scope& scope) {
    const auto host = url_host(url);
    const auto denied = [&] { return std::find(rules_->denied_hosts.begin(), rules_->denied_hosts.end(), host) != rules_->denied_hosts.end(); };
    if (host.empty() || denied() || lists(research_, "denied_hosts", host) ||
        (research_.is_object() && research_.str("source_policy") == "configured_only" && !lists(research_, "allowed_hosts", host))) return std::nullopt;
    if (scope.permits(url)) return scope;
    if (!rules_->observed_public || (!hosts_.count(host) && static_cast<long long>(hosts_.size()) >= rules_->max_extra_hosts)) return std::nullopt;
    std::set<std::string> hosts(scope.allowed_hosts.begin(), scope.allowed_hosts.end());
    hosts.insert(hosts_.begin(), hosts_.end());
    hosts.insert(host);
    if (research_.is_object() && static_cast<long long>(hosts.size()) > research_.integer("max_source_hosts")) return std::nullopt;
    auto wider = scope;
    wider.allowed_hosts.assign(hosts.begin(), hosts.end());
    try { wider.check(); } catch (const std::invalid_argument&) { return std::nullopt; }
    if (!wider.permits(url)) return std::nullopt;
    hosts_.insert(host);
    return wider;
}

void ReferenceBook::restore(const StepRows& rows, const std::vector<std::string>& hosts) {
    std::set<std::string> observed;
    for (const auto* row : rows) {
        const auto key = [](const json::Value& record) { return Page{record.find("source")->str("url"), record.find("source")->str("sha256")}; };
        if (const auto* query = row->find("reference_query"); query && query->is_object()) {
            queries_.insert(key(*query));
            parents_.insert(key(*query));
        }
        if (const auto* made = row->find("reference"); made && made->is_object() && made->str("outcome") == "queued") {
            const auto target = made->find("reference")->str("target_url");
            parents_.insert(key(*made));
            queued_.insert(target);
            ++queued_by_parent_[key(*made)];
            observed.insert(url_host(target));
        }
    }
    if (!hosts.empty() && (!rules_ || static_cast<long long>(hosts.size()) > rules_->max_extra_hosts || !std::all_of(hosts.begin(), hosts.end(), [&](const auto& host) { return observed.count(host); })))
        throw std::invalid_argument("the saved run reads sites that no citation in its log led to");
    hosts_ = {hosts.begin(), hosts.end()};
}

}  // namespace ghn::ai
