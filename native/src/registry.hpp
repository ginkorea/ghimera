#pragma once
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ghn {
struct Site;
class SiteReader;

enum class ReaderKind { pages, forum, rows, stream, channel };
enum class Route { listing, discovery, dedicated, site };
struct Reader {
    const char* seed;
    ReaderKind kind;
    Route route;
    std::unique_ptr<SiteReader> (*create)() = nullptr;
};

const Reader* reader_for(std::string_view seed);
const std::vector<std::string>& seed_kinds();

enum class Stage { discover, request, response, read, related };
enum class Ability { revisit, pictures, comments };
struct AbilityRule {
    Ability id;
    const char* name;
    Stage stage;
    std::span<const ReaderKind> readers;
    bool (*configured)(const Site&);
    const char* requires_setting;
};

// Returns the active stages in engine order. Older recipes infer the selection.
// An explicit selection is checked against the settings so nothing is silently lost.
std::span<const AbilityRule> ability_registry();
struct AbilityPlan {
    std::vector<const AbilityRule*> ordered;
    bool has(Ability id) const {
        for (const auto* a : ordered) if (a->id == id) return true;
        return false;
    }
};
AbilityPlan plan_abilities(const Site&, const std::vector<std::string>* selected = nullptr);
}  // namespace ghn
