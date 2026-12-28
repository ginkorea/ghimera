#pragma once
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace ghn {
struct Site;
struct Seed;
class SiteReader;

enum class ReaderKind { pages, forum, rows, stream, channel, artifact };
// The research planner can request a bounded, replayable response. Protocols
// which need their own session, cursor or long-running subscription opt out.
enum class ResearchInput { dedicated_only, html, feed, structured };
enum class Route { listing, discovery, dedicated, site };
struct ReaderRequirement {
    const char* capability = nullptr;
    const char* refusal = nullptr;
    bool worker = false;
};
struct Reader {
    const char* seed;
    ReaderKind kind;
    Route route;
    std::unique_ptr<SiteReader> (*create)() = nullptr;
    ResearchInput research = ResearchInput::dedicated_only;
    ReaderRequirement requires_service{};
};

std::span<const Reader> reader_registry();
const Reader* reader_for(std::string_view seed);
const Reader* reader_for(const Site&, const Seed&);
const std::vector<std::string>& seed_kinds();

enum class Stage { discover, request, response, read, related };
struct Discovery;
struct BeforeRequest;
struct Received;
struct ReadItem;
struct RelatedItems;
using Hook = std::variant<void (*)(Discovery&), void (*)(BeforeRequest&), void (*)(Received&),
                          void (*)(ReadItem&), void (*)(RelatedItems&)>;

enum class Ability { revisit, pictures, comments };
struct AbilityRule {
    Ability id;
    const char* name;
    Hook hook;
    constexpr Stage stage() const { return static_cast<Stage>(hook.index()); }
    std::span<const ReaderKind> readers;
    bool (*configured)(const Site&);
    const char* requires_setting;
    // A format may need a particular input, e.g. a link array on a row.
    const char* (*missing_input)(const Seed&, const Reader&) = nullptr;
};

// Returns the active stages in engine order. Older recipes infer the selection.
// An explicit selection is checked against the settings so nothing is silently lost.
std::span<const AbilityRule> ability_registry();

// Dispatch by the type of data available at this boundary. Avoid rebuilding
// a plan on each row, and check only the settings for hooks at this stage.
template <class Context>
void apply_abilities(const Site& site, Context context) {
    for (const auto& rule : ability_registry())
        if (auto hook = std::get_if<void (*)(Context&)>(&rule.hook); hook && rule.configured(site))
            (*hook)(context);
}

struct AbilityPlan {
    std::vector<const AbilityRule*> ordered;
    bool has(Ability id) const {
        for (const auto* a : ordered) if (a->id == id) return true;
        return false;
    }
};
AbilityPlan plan_abilities(const Site&, const std::vector<std::string>* selected = nullptr);
}  // namespace ghn
