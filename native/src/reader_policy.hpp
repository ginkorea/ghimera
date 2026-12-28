#pragma once

#include "reader.hpp"

namespace ghn {

// Translate the source contracts of existing recipes into acquisition rules.
// These constraints apply on every redirect as well as the original request.
struct ReaderPolicy {
    bool public_paths;
    bool ranked;
    bool public_scope;
    bool declared_agent;
    bool record_response;
    int robots_limit;

    explicit ReaderPolicy(const Site&);
    void constrain(Gate&, const Site&, const RunnerOptions&, bool attachment = false) const;
    const char* response_refusal(const Site&, const Response&) const;
    bool allows(Visit&, const std::string& url) const;
};

bool plain_article_source(const Spec&, const Site&);
bool item_access_refused(const Site&, const std::string& url, const Response&);
bool matches_legacy_item(const Spec&, const Extracted&, const EventRecord*, const SeenItem&);
std::string observation_scope(const Spec&, const Site&, const Extracted&);

}  // namespace ghn
