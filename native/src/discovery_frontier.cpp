#include "discovery_frontier.hpp"

#include <algorithm>
#include <array>

#include "discovery_links.hpp"
#include "page_collector.hpp"
#include "record_json.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {
constexpr size_t capacity = 512;
}

std::vector<State::PublisherLead> discovery_order(State& state, const Spec& spec, const Site& site,
                                                  std::vector<State::PublisherLead> current, int limit) {
    auto oldest = state.pending_watch_leads(spec.watch_id, site.site_id, limit);
    if (!site.discovery_depth || oldest.empty() || current.empty()) return oldest;
    const auto scope = "article_turn:" + spec.watch_id;
    const bool history_first = state.control_get(scope, site.site_id) == "history";
    state.control_set(scope, site.site_id, history_first ? "current" : "history");
    if (history_first) oldest.swap(current);
    std::set<std::string> emitted;
    std::vector<State::PublisherLead> ordered;
    auto first = current.begin(), second = oldest.begin();
    const auto append = [&](auto& next, const auto end) {
        while (next != end && ordered.size() < static_cast<size_t>(limit)) {
            auto& lead = *next++;
            if (emitted.insert(std::get<0>(lead)).second) {
                ordered.push_back(std::move(lead));
                break;
            }
        }
    };
    while ((first != current.end() || second != oldest.end()) && ordered.size() < static_cast<size_t>(limit)) {
        append(first, current.end());
        append(second, oldest.end());
    }
    return ordered;
}

DiscoveryFrontier::DiscoveryFrontier(State& state, const Spec& spec, const Site& site, Coverage& coverage, double now,
                                     std::vector<DiscoveryPage>& roots)
    : state_(state), site_(site), coverage_(coverage), scope_("discovery:" + spec.watch_id), revision_(spec.digest),
      now_(now) {
    std::vector<DiscoveryPage> pending;
    for (const auto& page : roots)
        queued_.insert(page.url);
    if (auto saved = state_.control_get(scope_, site.site_id)) {
        auto data = json::parse(*saved);
        if (data.str("revision") == revision_) {
            round_ = data.integer("round");
            last_ = data.str("last");
            const auto* rows = data.find("pending");
            if (!rows || !rows->is_array() || rows->size() > capacity)
                throw std::runtime_error("invalid discovery checkpoint");
            const PageNavigation nav(site);
            for (const auto& row : rows->as_array()) {
                const auto seed = std::ranges::find_if(
                    roots, [&](const auto& q) { return q.seed->kind == "list" && q.url == row.str("seed"); });
                const auto target = row.str("url");
                const auto depth = row.integer("depth");
                if (seed == roots.end() || depth < 1 || depth > site.discovery_depth || !is_authored_http_url(target) ||
                    !site.allows(url_host(target)) || url_origin(target) != url_origin(seed->url) ||
                    nav.stopped(target) || !navigation_query(target) || !row.has("added"))
                    throw std::runtime_error("discovery checkpoint conflicts with the approved site");
                if (!queued_.insert(target).second) continue;
                pending.push_back({seed->seed,
                                   target,
                                   false,
                                   {},
                                   static_cast<int>(depth),
                                   row.find("added")->as_number(),
                                   row.str("parent"),
                                   row.str("digest"),
                                   row.str("ancestry")});
                coverage_.lead(target, row.str("parent"), row.str("digest"));
            }
        }
    }
    // A landing page, rotating remaining heads and FIFO archive work each
    // get a turn even when a round permits only a single request.
    std::array<std::vector<DiscoveryPage>, 3> lanes;
    for (auto& page : roots) {
        const bool landing = lanes[0].empty() && page.seed->kind == "list";
        lanes[landing ? 0 : 1].push_back(std::move(page));
    }
    auto& others = lanes[1];
    const auto last = std::ranges::find_if(others, [&](const auto& q) { return sha256_hex(q.url) == last_; });
    if (last != others.end()) std::rotate(others.begin(), std::next(last), others.end());
    lanes[2] = std::move(pending);
    roots.clear();
    for (size_t i = 0; i < std::max({lanes[0].size(), lanes[1].size(), lanes[2].size()}); ++i)
        for (size_t j = 0; j < 3; ++j) {
            auto& lane = lanes[(round_ + j) % 3];
            if (i < lane.size()) roots.push_back(std::move(lane[i]));
        }
}
void DiscoveryFrontier::served(const DiscoveryPage& page) {
    if (page.depth == 0) {
        const auto first = std::ranges::find_if(site_.seeds, [](const auto& s) { return s.kind == "list"; });
        if (first == site_.seeds.end() || page.seed != &*first) last_ = sha256_hex(page.url);
    }
}
void DiscoveryFrontier::follow(const DiscoveryPage& page, const std::string& target, const std::string& digest,
                               std::vector<DiscoveryPage>& queue) {
    if (url_origin(page.seed->url) != url_origin(target) || !is_authored_http_url(target)) {
        coverage_.refuse(target, "out_of_scope");
        return;
    }
    if (queued_.contains(target) || page.ancestry.find(sha256_hex(target)) != std::string::npos) {
        coverage_.mark(target, "duplicate");
        return;
    }
    if (page.depth >= site_.discovery_depth || target.size() > 2048 || queue.size() >= capacity) {
        coverage_.refuse(target, page.depth >= site_.discovery_depth ? "depth_limit" : "frontier_limit");
        return;
    }
    queued_.insert(target);
    queue.push_back({page.seed,
                     target,
                     false,
                     {},
                     page.depth + 1,
                     now_,
                     page.url,
                     digest,
                     page.ancestry + sha256_hex(page.url) + ":" + digest + ";"});
}
std::function<void()> DiscoveryFrontier::checkpoint(const std::vector<DiscoveryPage>& queue) {
    json::Array pending;
    auto oldest = now_;
    for (const auto& page : queue) {
        coverage_.refuse(page.url, "page_limit");
        if (!page.depth) continue;
        oldest = std::min(oldest, page.added);
        pending.push_back(ai::fields({{"url", page.url},
                                      {"seed", page.seed->url},
                                      {"parent", page.parent},
                                      {"digest", page.digest},
                                      {"depth", page.depth},
                                      {"added", page.added},
                                      {"ancestry", page.ancestry}}));
    }
    coverage_.frontier(site_.site_id, queue.size(), oldest, now_, round_ + 1);
    auto saved = json::dump(
        ai::fields({{"revision", revision_}, {"last", last_}, {"round", round_ + 1}, {"pending", std::move(pending)}}));
    return [state = &state_, scope = scope_, id = site_.site_id, saved = std::move(saved)] {
        state->control_set(scope, id, saved);
    };
}
}  // namespace ghn
