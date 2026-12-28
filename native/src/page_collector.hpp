#pragma once

#include "fetch.hpp"
#include "pages.hpp"
#include "rx.hpp"

namespace ghn {

// Compile once per discovery pass, even when a list contains thousands of links.
class PageNavigation {
public:
    struct Target {
        std::string url;
        bool section = false, article = false, next = false;
    };
    explicit PageNavigation(const Site& site);
    bool stopped(const std::string& url) const;
    bool selected(const std::string& url) const;
    Target classify(const Seed& seed, const std::string& base, const std::string& link, const std::string& text,
                    bool publisher, bool durable) const;

private:
    const Site& site_;
    std::vector<Regex> stop_, follow_, explore_, paginate_;
    std::vector<std::string> terms_;
};

// A borrowed view of one validated site for one invocation. The caller owns
// transport, budgets and checkpoints. No state survives a change of workflow.
class PageCollector {
public:
    PageCollector(const Spec& spec, const Site& site, const PageReader& parser)
        : spec_(spec), site_(site), parser_(parser) {}

    std::string cache_prefix(bool durable, const std::string& page_namespace) const;
    FeedRead discover(const Seed& seed, const Response& response, const std::string& rendered) const;
    Extracted article(const Response& response, const std::string* rendered, const std::string& link_text,
                      const std::string& date_hint, bool drifted, const FieldMemory* fields) const;

private:
    const Spec& spec_;
    const Site& site_;
    const PageReader& parser_;
};

}  // namespace ghn
