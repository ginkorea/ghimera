#include "page_frontier.hpp"

#include <algorithm>
#include <climits>
#include "discovery_frontier.hpp"
#include "publisher.hpp"
#include "reader.hpp"
#include "run_context.hpp"

namespace ghn {

void PageFrontier::finish(State& state, const Spec& spec, const Site& site, const std::string& url) const {
    if (indexed.contains(url)) state.finish_index_link(spec.watch_id, site.site_id, url);
    if (tracked(url)) finish_discovery(state, spec, site, url);
    if (settled_with_item()) state.finish_publisher_lead(spec.watch_id, site.site_id, url);
}

namespace {
void checkpoint(State& state, const PageFrontier& pages) {
    if (!pages.complete || pages.checkpoints.empty()) return;
    state.transaction([&] {
        for (const auto& save : pages.checkpoints)
            save();
    });
}

void merge_index(PageFrontier& pages, State& state, const Spec& spec, const Site& site) {
    auto& cands = pages.leads;
    auto& indexed = pages.indexed;
    const auto& discovered = pages.discovered;
    auto links = state.pending_index_links(spec.watch_id, site.site_id, site.max_items_per_run);
    std::vector<State::PublisherLead> merged;
    merged.reserve(cands.size() + links.size());
    const bool prefer_index = pages.index_first.value_or(false);
    const auto append_ordinary = [&](size_t i) {
        if (i < cands.size() && !indexed.count(std::get<0>(cands[i]))) merged.push_back(cands[i]);
    };
    for (size_t i = 0; i < std::max(cands.size(), links.size()); ++i) {
        if (!prefer_index) append_ordinary(i);
        if (i < links.size()) {
            std::string url = links[i].url;
            const auto ordinary = discovered.find(url);
            if (ordinary == discovered.end())
                merged.emplace_back(url, "", "");
            else if (ordinary->second > i || (prefer_index && ordinary->second == i))
                merged.push_back(cands[ordinary->second]);
            indexed.emplace(std::move(url), std::move(links[i]));
        }
        if (prefer_index) append_ordinary(i);
    }
    cands = std::move(merged);
}

struct SitemapTurn {
    std::string scope, next;
    int allowance;
};

// Keep each pre-existing cursor and its initial turn when a watch has
// room for only a single listing or sitemap request.
SitemapTurn sitemap_turn(State& state, const Spec& spec, const Site& site, int limit, bool editions, bool mixed) {
    if (!mixed) return {{}, {}, limit};
    if (limit != 1) return {{}, {}, limit / 2};
    if (editions) {
        const auto scope = "publisher_discovery_turn:" + spec.watch_id;
        const bool map = state.control_get(scope, site.site_id) != "list";
        return {scope, map ? "list" : "sitemap", map ? 1 : 0};
    }
    if (!site.discovery_depth) return {{}, {}, 1};
    const auto scope = "sitemap_turn:" + spec.watch_id;
    const bool map = state.control_get(scope, site.site_id) == "sitemap";
    state.control_set(scope, site.site_id, map ? "listing" : "sitemap");
    return {{}, {}, map ? 1 : 0};
}
}  // namespace

void PageFrontier::commit(State& state, const Spec& spec, const Site& site) const {
    checkpoint(state, *this);
    if (index_first) state.set_index_first(spec.watch_id, site.site_id, !*index_first);
}

PageFrontier Runner::discover_pages(Run& run, const Site& site, const ForumAdapter* forum, bool discovery_only) {
    const auto& spec = run.spec;
    const auto cancelled = [&] { return options_.cancelled && options_.cancelled(); };
    const auto seeded = [&](std::string_view kind) {
        return std::ranges::any_of(site.seeds, [&](const Seed& seed) { return seed.kind == kind; });
    };
    const bool editions = site.keeps_discovery_url();
    const bool list = seeded("list"), direct = seeded("item");
    const bool entries = std::ranges::any_of(site.seeds, [](const auto& seed) { return seed.lists_entries(); });
    PageFrontier pages;
    pages.has_index = seeded("index");
    const bool mixed_index = pages.has_index && (direct || list || entries);
    if (mixed_index) pages.index_first = state_.index_first(spec.watch_id, site.site_id);
    pages.publication_hints = editions || (!forum && !site.message_rows && entries);
    if (editions)
        pages.queue = PageFrontier::Queue::editions;
    else if (site.dynamic || site.discovery_depth || mixed_index || pages.publication_hints || (forum && list) ||
             seeded("sitemap") || seeded("search") || !site.read_linked.empty() || site.references)
        pages.queue = PageFrontier::Queue::watch;
    const bool durable = pages.queue == PageFrontier::Queue::watch;
    const bool draining = run.discovery.limit && !discovery_only;
    SitemapTurn turn{};
    if (draining) {
        // Direct seeds spend article capacity only. The separate discovery
        // pass already visited the lists under its own request budget.
        for (const auto& seed : site.seeds)
            if (seed.kind == "item") {
                auto url = publisher_url(seed.url);
                if (!url.empty()) pages.leads.emplace_back(std::move(url), "", "");
            }
    } else {
        int limit = site.max_pages_per_run;
        if (run.discovery.limit) {
            std::lock_guard<std::mutex> guard(run.discovery.mu);
            limit = std::min(limit, run.discovery.allowance.at(site.site_id));
        }
        std::vector<std::string> roots;
        for (const auto& seed : site.seeds)
            if (seed.kind == "sitemap") roots.push_back(publisher_url(seed.url));
        if (!roots.empty() && (editions || !state_.watch_frontier_full(spec.watch_id, site.site_id))) {
            const bool mixed = list || seeded("feed") || (editions && direct && !spec.publisher_limits);
            turn = sitemap_turn(state_, spec, site, limit, editions, mixed);
            limit -= discover_sitemaps(run, site, roots, turn.allowance);
        }
        pages.leads =
            candidates(run, site, pages.checkpoints, pages.complete, limit, durable, pages.index_first, forum);
    }

    const bool queued = !editions || state_.queue_publisher_leads(spec.watch_id, site.site_id, pages.leads);
    if (!queued) run.refuse(site.seeds.front().url, "publisher_frontier_full", "draining the saved article frontier");
    if (pages.queue != PageFrontier::Queue::transient) {
        if (queued && !cancelled()) checkpoint(state_, pages);
        pages.checkpoints.clear();
        if (!turn.next.empty() && !cancelled()) state_.control_set(turn.scope, site.site_id, turn.next);
        if (discovery_only) return pages;
        if (editions)
            pages.leads = state_.publisher_leads(spec.watch_id, site.site_id, site.max_items_per_run);
        else {
            // Known leads can be acknowledged without an article request.
            const auto limit = mixed_index ? site.max_items_per_run : std::max(500, site.max_items_per_run);
            pages.leads = discovery_order(state_, spec, site, std::move(pages.leads), limit);
        }
    }
    if (durable || pages.has_index)
        for (size_t i = 0; i < pages.leads.size(); ++i)
            pages.discovered.emplace(std::get<0>(pages.leads[i]), i);
    if (pages.has_index) {
        read_indexes(run, site, forum);
        if (cancelled()) {
            pages.interrupted = true;
            run.count(site, "index_links_pending", state_.pending_index_count(spec.watch_id, site.site_id, INT_MAX));
        } else
            merge_index(pages, state_, spec, site);
    }
    return pages;
}

}  // namespace ghn
