#pragma once
#include "forum.hpp"
#include "state.hpp"

namespace ghn::forum_growth {

struct Read {
    std::string key, url;
    int listed;
    double last_read;
};

struct Ready {
    std::vector<Read> reads;
    int waiting = 0;
};

void note(State&, const Spec&, const ForumAdapter&, const std::string& key, const State::PublisherLead&);
Ready due(State&, const Spec&, const Site&, double now);
void attempt(State&, const Spec&, const Read&, double now);
void finish(State&, const Spec&, const Read&);

}  // namespace ghn::forum_growth
