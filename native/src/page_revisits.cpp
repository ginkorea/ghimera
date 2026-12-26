#include "ability_context.hpp"
#include "page_revisits.hpp"

#include <algorithm>
#include "copies.hpp"
#include "publisher.hpp"
#include "publisher_state.hpp"

namespace ghn {

void discover_revisits(Discovery& context) {
    context.revisits.discover(context.candidates);
}

std::string page_item_key(const Spec& spec, const Site& site, const std::string& listed) {
    const auto url = spec.duplicates ? without_tracking(listed, *spec.duplicates) : listed;
    return spec.publisher_articles ? publisher_item_key(site, url) : item_key(site, url);
}

PageRevisits::PageRevisits(Visit& visit, bool forum, const std::vector<State::PublisherLead>& candidates)
    : visit_(visit), schedule_(visit.site.revisit_after_seconds) {
    if (visit.site.adaptive_revisit || !visit.site.revisit_after_seconds.empty() || visit.spec.publisher_articles)
        for (const auto& c : candidates) listed_.insert(std::get<0>(c));
    if (forum && visit.spec.record_source == "ptt" && !visit.site.revisit_after_seconds.empty()) {
        retry_scope_ = "ptt_revisit_retry:" + visit.spec.watch_id;
        retry_seconds_ = visit.site.revisit_after_seconds.front();
    }
}

void PageRevisits::discover(std::vector<State::PublisherLead>& candidates) {
    const auto& spec = visit_.spec;
    const auto& site = visit_.site;
    if (std::all_of(site.seeds.begin(), site.seeds.end(),
                    [](const auto& seed) { return seed.kind == "records"; })) return;
    int deferred = 0;
    std::optional<PublisherScope> scope;
    if (spec.publisher_articles) scope.emplace(site);
    // Structured rows are revisited through their document. A legacy Python
    // key may enter this queue only if the URL still identifies the same item.
    const auto from_url = [&](const std::string& key, const std::string& url) {
        if (key != page_item_key(spec, site, url) || (scope && !scope->article(url))) return false;
        if (!held(key)) return true;
        if (!listed_.count(url)) ++deferred;
        return false;
    };
    for (const auto& url : visit_.state.due_revisits(spec.watch_id, site.site_id, site.revisit_after_seconds,
                                                     visit_.now(), 500, from_url, site.adaptive_revisit))
        if (!listed_.count(url)) candidates.emplace_back(url, "", "");
    if (deferred) note_deferred(deferred);
}

bool PageRevisits::fresh_discovery(const std::string& url) const {
    return visit_.spec.publisher_articles && listed_.count(url);
}

bool PageRevisits::due(const SeenItem& item, double now) const {
    if (const auto policy = visit_.site.adaptive_revisit)
        return policy.next(item.last_seen, item.last_changed) <= now;
    return schedule_.due(item.first_seen, item.revisits, now);
}

bool PageRevisits::held(const std::string& key) const {
    if (retry_seconds_ <= 0) return false;
    const auto saved = visit_.state.control_get(retry_scope_, key);
    return saved && json::parse(*saved).as_number() > visit_.now();
}

void PageRevisits::note_deferred(int count) { visit_.count("ptt_revisits_deferred", count); }

void PageRevisits::defer(const std::string& key) {
    if (retry_seconds_ > 0)
        visit_.state.control_set(retry_scope_, key, json::dump(json::Value(visit_.now() + retry_seconds_)));
}

void PageRevisits::succeeded(const std::string& key) {
    if (retry_seconds_ > 0) visit_.state.control_erase(retry_scope_, key);
}

}  // namespace ghn
