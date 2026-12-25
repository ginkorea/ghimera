#pragma once

#include <set>
#include "reader.hpp"
#include "revisit.hpp"

namespace ghn {

std::string page_item_key(const Spec&, const Site&, const std::string& url);

// Merge due direct reads with new discoveries. Only a completed read advances
// the stored age. Temporary failures can hold a URL without consuming an age.
class PageRevisits {
    Visit& visit_;
    Revisit schedule_;
    std::set<std::string> listed_;
    std::string retry_scope_;
    int retry_seconds_ = 0;

public:
    PageRevisits(Visit&, bool forum, const std::vector<State::PublisherLead>&);
    void discover(std::vector<State::PublisherLead>& candidates);
    bool fresh_discovery(const std::string& url) const;
    bool due(const SeenItem& item, double now) const;
    bool held(const std::string& key) const;
    void note_deferred(int count = 1);
    void defer(const std::string& key);
    void succeeded(const std::string& key);
};

}  // namespace ghn
