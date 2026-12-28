#pragma once

#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "state.hpp"

namespace ghn {
struct Site;
struct Spec;

// The persisted queues have different acknowledgement boundaries. A
// discovery URL can only leave the edition queue with its article or
// after the last pending comment has been committed.
struct PageFrontier {
    enum class Queue { transient, watch, editions };
    Queue queue = Queue::transient;
    std::vector<State::PublisherLead> leads;
    std::map<std::string, IndexLink> indexed;
    std::map<std::string, size_t> discovered;
    std::vector<std::function<void()>> checkpoints;
    std::optional<bool> index_first;
    bool complete = true, interrupted = false, has_index = false, publication_hints = false;

    bool settled_with_item() const { return queue == Queue::editions; }
    bool tracked(const std::string& url) const { return queue == Queue::watch && discovered.contains(url); }
    void finish(State&, const Spec&, const Site&, const std::string& url) const;
    void commit(State&, const Spec&, const Site&) const;
};
}  // namespace ghn
