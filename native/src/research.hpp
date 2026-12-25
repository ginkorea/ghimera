// A research run: a question broken into sub-questions and searches, sites found by searching and by following links
// and citations, every page read and graded, and round after round until each sub-question is answered with quotes
// and a second AI has checked every claim, or nothing new turns up. Every step is in the run's log, and a run that
// was stopped goes on from its last saved place without paying for an answer twice.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "research_recipe.hpp"
#include "state.hpp"

namespace ghn::ai {
class QuestionDocuments;
}

namespace ghn::research {

// What a run works with. Tests put their own in place of the network.
struct World {
    ai::PageSource& pages;
    ServiceWire& services;  // models, encoders and search engines
    State& state;           // what the search engines were asked today, and the index of copies
    std::string reader = "ghimera-native";       // what turns a page into text, as the records name it
    std::shared_ptr<corpus::Library> store = {};  // needed with [research.retained_evidence] or a search of the store
    corpus::PassageReranker* reranker = nullptr;
    std::optional<ai::References> references = {};
    ai::QuestionDocuments* files = nullptr;  // the same as `pages`, when it reads pictures, scans or the owner's own files
    std::function<std::unique_ptr<AiModel>(const ai::ModelService&)> model = {};
    std::optional<SearchPlan> searches = {};
    std::function<double()> clock = {}, now = {};  // seconds: for how long things took, and of the day
    std::function<void(double)> sleep = {};
    std::function<bool()> cancelled = {};
};

// The run was paused after a round, as asked; `receipt` is a ghimera.checkpoint-receipt/1.
struct Paused {
    Value receipt;
};
// The run was stopped from outside. Its log is not sealed, so it can be gone on with.
struct Interrupted : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Saved {
    std::string sha256;
    Value record;  // a research checkpoint or one of the control snapshots
    long long rows = 0;  // of the log, when it was saved
};
// Where a run was last saved, or nothing. Throws when the file is not one of this run and recipe.
std::optional<Saved> last_saved(const Recipe& recipe, const std::string& run_id);
std::optional<Saved> saved_checkpoint(const Recipe& recipe, const std::string& run_id);

class ResearchRun {
public:
    ResearchRun(const Recipe& recipe, World world);
    ~ResearchRun();
    // Each returns the run's ResearchResult record and seals its log. `pause_after`: rounds, 0 for none.
    // Throws Paused, Interrupted, SpecError for a request the recipe cannot take, and AiError or JournalError when
    // the run cannot start or cannot be written down.
    Value run(const Value& request, const std::string& run_id, long long pause_after = 0);
    Value go_on(const Saved& from, const std::string& run_id, long long pause_after = 0);
    // For a run that was cut off before its first place was saved: begins again in the same log, which gives the
    // answers it holds.
    Value begin_again(const Value& request, const std::string& run_id, long long pause_after = 0);

private:
    const Recipe& recipe_;
    World world_;
};

}  // namespace ghn::research
