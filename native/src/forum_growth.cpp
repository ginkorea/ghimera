#include "forum_growth.hpp"

#include <algorithm>
#include <tuple>

#include "util.hpp"

namespace ghn::forum_growth {

// Threads outlive their scheduled revisits. The board list says how many posts each has, so a thread
// is queued only when it grew. The queue is durable: a list that stops changing keeps its pending reads.
void note(State& state, const Spec& spec, const ForumAdapter& forum, const std::string& key,
                               const State::PublisherLead& lead) {
    const auto& [url, text, _] = lead;
    const auto listed = forum.listed_posts(text);
    if (!listed) return;
    const auto conversation = state.conversation(spec.watch_id, key);
    if (conversation && conversation->closed) return;
    const auto counted = state.control_get("forum_listed:" + spec.watch_id, key);
    if (!conversation && !counted) {
        // Known before posts were kept: its growth starts here, and its older posts stay uncollected.
        state.control_set("forum_listed:" + spec.watch_id, key, std::to_string(*listed));
        return;
    }
    // The count at the last growth read also bounds it, so a list that overstates a thread is read once.
    if (*listed <= std::max(conversation ? conversation->post_count : 0, counted ? std::stoi(*counted) : 0)) return;
    const auto scope = "forum_growth:" + spec.watch_id;
    auto pending = json::parse(state.control_get(scope, key).value_or("{}"));
    if (pending.integer("listed") == *listed) return;
    pending.set("url", url);
    pending.set("listed", *listed);
    state.control_set(scope, key, json::dump(pending));
}

Ready due(State& state, const Spec& spec, const Site& site, double now) {
    Ready result;
    const auto prefix = site.site_id + ":";
    const auto scope = "forum_growth:" + spec.watch_id;
    const double interval = site.conversation->follow_growth_seconds;
    const double scheduled = site.revisit_after_seconds.empty() ? 0 : site.revisit_after_seconds.back();
    const auto room = static_cast<size_t>(site.conversation->growth_reads_per_run);
    // The newest of the selected reads is at the front. Break ties by the
    // durable item key just as a stable sort of the ordered cursor would.
    auto older = [](const Read& a, const Read& b) {
        return std::tie(a.last_read, a.key) < std::tie(b.last_read, b.key);
    };
    auto& reads = result.reads;
    for (auto after = prefix;;) {
        const auto rows = state.pending_growth(spec.watch_id, after, 500);
        bool more = rows.size() == 500;
        for (const auto& row : rows) {
            if (!row.key.starts_with(prefix)) { more = false; break; }
            after = row.key;
            if (!row.known) { state.control_erase(scope, row.key); continue; }
            if (row.revisits < static_cast<int>(site.revisit_after_seconds.size()) &&
                now - row.first_seen < scheduled + interval) continue;
            const auto pending = json::parse(row.value);
            if (row.closed || (row.posts >= 0 && row.posts >= pending.integer("listed"))) {
                state.control_erase(scope, row.key);
                continue;
            }
            ++result.waiting;
            const auto* attempted = pending.find("attempted_at");
            const double last = std::max(row.last_seen, attempted ? attempted->as_number() : 0.0);
            if (now - last < interval || !room) continue;
            if (reads.size() == room) {
                if (last >= reads.front().last_read) continue;  // keys arrive in ascending order
                std::pop_heap(reads.begin(), reads.end(), older);
                reads.pop_back();
            }
            reads.push_back({row.key, pending.str("url"), static_cast<int>(pending.integer("listed")), last});
            std::push_heap(reads.begin(), reads.end(), older);
        }
        if (!more) break;
    }
    std::sort_heap(reads.begin(), reads.end(), older);
    return result;
}

void attempt(State& state, const Spec& spec, const Read& growth, double now) {
    json::Value pending = json::Value::object();
    pending.set("url", growth.url);
    pending.set("listed", growth.listed);
    pending.set("attempted_at", now);
    state.control_set("forum_growth:" + spec.watch_id, growth.key, json::dump(pending));
}

void finish(State& state, const Spec& spec, const Read& growth) {
    state.transaction([&] {
        state.control_set("forum_listed:" + spec.watch_id, growth.key, std::to_string(growth.listed));
        state.control_erase("forum_growth:" + spec.watch_id, growth.key);
    });
}

}  // namespace ghn::forum_growth
