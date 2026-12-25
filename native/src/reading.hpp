// How a response becomes text beyond the plain reader in html.cpp: what is no page at all, the
// second reader (crawl4ai's pruning filter and Markdown, as the Python reader used them), and
// finding a field again after a redesign (scrapling's adaptive selectors).
#pragma once
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"

struct _xmlNode;

namespace ghn {

// What a body is when it is no page ("a Word document (.docx)"), "" when it can be read as text.
std::string binary_kind(const std::string& body, const std::string& content_type);

struct StrongText {
    std::string text;      // Markdown without the blocks that scored as clutter
    std::string unpruned;  // the same before scoring
    bool timed_out = false;
};
StrongText strong_text(const std::vector<::_xmlNode*>& elements, const StrongReader& rules,
                       const std::set<std::string>& excluded, const std::string& base_url);

// Where an element sits and what it carries, to know it again on a page built differently.
json::Value fingerprint(::_xmlNode* element);
double similarity(const json::Value& held, const json::Value& candidate);  // 0 to 100
// The most similar element under root, when it reaches min_percent.
::_xmlNode* find_again(::_xmlNode* root, const json::Value& held, int min_percent);

// What a site's fields looked like when their selectors last matched.
struct FieldMemory {
    std::function<std::optional<json::Value>(const std::string& field)> load;
    std::function<void(const std::string& field, const json::Value& print)> save;
};

// How a site's own selectors have been doing (selector_miss_limit). Changing them starts afresh.
struct SelectorHealth {
    int pages = 0, misses = 0;  // misses: pages in a row with a field not found
    bool set_aside = false;     // the general reader has taken over
    std::vector<std::string> fields;  // not found on the last page
    std::string last_url;
};
class State;
SelectorHealth selector_health(State& state, const std::string& watch, const Site& site);
void save_selector_health(State& state, const std::string& watch, const Site& site, const SelectorHealth& health);
void reset_selector_health(State& state, const std::string& watch, const Site& site);

}  // namespace ghn
