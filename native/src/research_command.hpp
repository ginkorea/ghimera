// `ghimera-native research --job FILE`: runs one research question as a job file says and seals the whole result.
// The job files are the Python version's (chimera.collector-command/1, ghimera.collector-command/2 to /9). Which
// sites may be read comes from decision files, as for every other command.
#pragma once
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "attended.hpp"
#include "corpus.hpp"
#include "fetch.hpp"
#include "recall.hpp"
#include "research_recipe.hpp"

namespace ghn::research {

// What the command line adds to a job.
struct JobOptions {
    std::vector<std::string> decisions, test_servers;
    std::string source = "web_news", store, state;  // files or folders, or none
    bool go_on = false;  // take the job's own run up again where it was last saved
    std::string documents = {};  // the machine's libraries for PDF, Word and picture files
    bool native_only = false;
};

// What tests put in place of the network and the clock.
struct CommandWorld {
    Transport* net = nullptr;
    ServiceWire* services = nullptr;
    std::function<void(double)> sleep = {};
    std::function<double()> clock = {};
    AttendedBrowser::Connect browser = {};
};

// Checks what the fields of a CommandOptions record say together; throws SpecError.
void check_job(const Value& job);
void check_credentials(const Recipe& recipe, const std::vector<const ServicePolicy*>& others);
bool uses_store(const Recipe& recipe);
// All that is known of the one model call whose outcome nobody knows (ghimera.model-unknown-observation/1), or with a
// person's decision about exactly that the one new attempt it allows. `snapshot` is the run's last saved place.
Value settle_unknown_call(const Recipe& recipe, const std::string& run_id, const std::string& snapshot, const Value* decision = nullptr);
// ghimera.checkpoint-receipt/1 when it was paused, chimera.research-archive/1 when it ended, or what was asked of an
// unknown model call. Throws Interrupted when stopped, and SpecError, AiError and others when it cannot be done.
Value run_job(const Value& job, const JobOptions& options, const std::function<bool()>& cancelled, const CommandWorld& world = {},
              std::shared_ptr<corpus::Library> store = {});
struct StoreJob {
    Value record;         // a ghimera.corpus-command-result/1
    std::string problem;  // why the pages could not be added, if they could not
};
// ghimera.collector-command/7: a job with a store of kept pages.
StoreJob run_store_job(const Value& job, const JobOptions& options, const std::function<bool()>& cancelled, const CommandWorld& world = {});

// 0: answered, or a question about a model call was; 1: ended without an answer; 2: refused; 3: paused; 130: stopped.
int research_command(const std::vector<std::string>& arguments, std::ostream& out, std::ostream& err, const std::function<bool()>& cancelled, const CommandWorld& world = {});

}  // namespace ghn::research
