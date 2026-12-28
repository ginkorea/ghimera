#include "compat/boards.hpp"
#include "ability_context.hpp"
#include "page_revisits.hpp"

#include <algorithm>
#include <map>
#include "copies.hpp"
#include "publisher.hpp"
#include "publisher_state.hpp"

namespace ghn {

void discover_revisits(Discovery& context) {
    context.revisits.discover(context.candidates);
}

std::string page_item_key(const Spec& spec, const Site& site, const std::string& listed) {
    const auto url = spec.duplicates ? without_tracking(listed, *spec.duplicates) : listed;
    return site.keeps_discovery_url() ? publisher_item_key(site, url) : item_key(site, url);
}

PageRevisits::PageRevisits(Visit& visit, bool forum, const std::vector<State::PublisherLead>& candidates)
    : visit_(visit), schedule_(visit.site.revisit_after_seconds) {
    if (visit.site.adaptive_revisit || !visit.site.revisit_after_seconds.empty() || visit.site.keeps_discovery_url())
        for (const auto& c : candidates) listed_.insert(std::get<0>(c));
    if (forum && visit.spec.output().pages == PageContract::board && !visit.site.revisit_after_seconds.empty()) {
        retry_scope_ = compat::boards::retry_prefix + visit.spec.watch_id;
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
    if (site.keeps_discovery_url()) scope.emplace(site);
    // Structured rows are revisited through their document. A legacy Python
    // key may enter this queue only if the URL still identifies the same item.
    const auto from_url = [&](const std::string& key, const std::string& url) {
        if (key != page_item_key(spec, site, url) || (scope && !scope->article(url))) return false;
        if (!held(key)) return true;
        if (!listed_.count(url)) ++deferred;
        return false;
    };
    auto due = visit_.state.due_revisits(spec.watch_id, site.site_id, site.revisit_after_seconds,
                                          visit_.now(), 500, from_url, site.adaptive_revisit);
    if (!due.empty() && !candidates.empty() && (site.adaptive_revisit || site.discovery_depth)) {
        // Keep listing metadata when a due URL is also on the current page.
        std::map<std::string, size_t> positions;
        for (size_t i = 0; i < candidates.size(); ++i) positions.emplace(std::get<0>(candidates[i]), i);
        std::vector<State::PublisherLead> reads;
        for (const auto& url : due) {
            if (auto pos = positions.find(url); pos != positions.end()) {
                auto& listed = candidates[pos->second];
                reads.push_back(std::move(listed));
                std::get<0>(listed).clear();
            } else
                reads.emplace_back(url, "", "");
        }
        std::vector<State::PublisherLead> work;
        for (auto& lead : candidates)
            if (!std::get<0>(lead).empty()) work.push_back(std::move(lead));
        // Rotate all three turns, even for watches with only one item per poll.
        const auto key = "revisit_turn:" + spec.watch_id;
        auto turn = visit_.state.control_get(key, site.site_id).value_or("0");
        visit_.state.control_set(key, site.site_id, turn == "0" ? "1" : turn == "1" ? "2" : "0");
        candidates.clear();
        auto read = reads.begin();
        size_t slot = turn == "2" ? 2 : turn == "1" ? 1 : 0;
        for (auto& lead : work) {
            if (slot == 2 && read != reads.end()) {
                candidates.push_back(std::move(*read++));
                slot = 0;
            }
            candidates.push_back(std::move(lead));
            ++slot;
        }
        candidates.insert(candidates.end(), std::make_move_iterator(read), std::make_move_iterator(reads.end()));
    } else {
        for (const auto& url : due)
            if (!listed_.count(url)) candidates.emplace_back(url, "", "");
    }
    if (deferred) note_deferred(deferred);
}

bool PageRevisits::fresh_discovery(const std::string& url) const {
    return visit_.site.keeps_discovery_url() && listed_.count(url);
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

void PageRevisits::note_deferred(int count) { visit_.count(compat::boards::deferred, count); }

void PageRevisits::defer(const std::string& key) {
    if (retry_seconds_ > 0)
        visit_.state.control_set(retry_scope_, key, json::dump(json::Value(visit_.now() + retry_seconds_)));
}

void PageRevisits::succeeded(const std::string& key) {
    if (retry_seconds_ > 0) visit_.state.control_erase(retry_scope_, key);
}

}  // namespace ghn
