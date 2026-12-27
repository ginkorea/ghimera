// Research questions through the token-protected port of `ghimera-native api` ([research] in --service FILE):
// POST /runs takes a question, and each one runs as its own process of this program, a few rounds at a time. What
// became of every job stands in one file each, so a restart knows them all; one that was cut off is held until a
// person decides, or goes on from its saved evidence. Finished runs go into the store of kept pages and the
// delivery queue, and only that step is tried again. Settings and job files are the Python version's
// (ghimera.collection-service/1 and /2).
#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "delivery.hpp"
#include "resources.hpp"
#include "private_api.hpp"
#include "profiles.hpp"
#include "research_command.hpp"

namespace ghn::publication { class Research; }
namespace ghn::research {

// Runs one job to its receipt, or stops early and throws Interrupted once `stopped` says so.
using Executor = std::function<Value(const Value& job, const std::string& run_id, const std::function<bool()>& stopped)>;
// Each job a process of `program`, told of the command's options; its complaints go to DIRECTORY/RUN.log.
Executor own_process(const std::string& program, const std::string& directory, JobOptions options);

class RunService {
public:
    // `table` is [research]. `run` in place of own_process and `services` in place of the network are for tests.
    RunService(const Value& table, JobOptions options, Executor run = {}, ServiceWire* services = nullptr, std::shared_ptr<Resources> resources = {},
               std::shared_ptr<publication::Research> publication = {});
    ~RunService();  // stops
    // Nothing when the address is not one of these routes.
    std::optional<ApiReply> answer(const ApiRequest& request);
    // Installed profiles use a deterministic admission key across the control and research stores.
    static Recipe read_base(const Value& command);
    static std::pair<Recipe, Value> derive(const profiles::Plan& plan, const Recipe& recipe, const std::string& source, long long max_input);
    std::string preview(const profiles::Plan& plan) const;
    long long input_room(const profiles::Plan& plan) const;
    Value submit_delegated(const profiles::Plan& plan, const std::string& key, const std::string& approved, const Value& evidence);
    Value submit_profile(const profiles::Plan& plan, const std::string& key, const std::string& approved = {});
    Value inspect(const std::string& id) const;
    bool contains_origin(const std::string& id, const std::string& origin) const;
    void drain(bool enabled);
    bool reserve_return(const std::string& id);
    void pending_returns(std::set<std::string> pending);
    std::set<std::string> staged_returns() const;
    void resolve_return(const std::string& id, const Value& decision);
    Value retire(const std::string& id, bool apply);
    bool retired_return(const std::string& id, const Value& receipt) const;
    Value health() const;
    Value manifest() const;
    void closing();  // takes no more work; what runs may finish
    void stop();     // waits shutdown_grace_seconds for it, then cuts it off, to be gone on with

private:
    struct Job {
        Value record;  // a ghimera.collection-job
        std::set<std::string> hosts;  // scheduling only, derived from the verified recipe
        bool active = false, cancelled = false;
    };
    ApiReply route(const std::string& method, const std::vector<std::string>& parts, const std::string& body);
    void open_jobs();
    Job& at(const std::string& run_id);
    Value change(const std::string& run_id, const std::string& phase, const std::vector<json::Member>& more = {});
    void save(Job& job, Value record);
    void launch(const std::string& run_id);
    void work();
    void run(const std::string& run_id, std::unique_lock<std::recursive_mutex>& lock);
    void rounds(const std::string& run_id, std::unique_lock<std::recursive_mutex>& lock);
    Value next_job(const Value& record) const;
    void hand_over(const std::string& run_id, std::unique_lock<std::recursive_mutex>& lock, const Value& archive = {});
    void hand_over_once(const std::string& run_id, std::unique_lock<std::recursive_mutex>& lock);
    bool has_ended(const std::string& run_id);
    bool unchanged(const Value& record) const;
    Value request_of(const std::string& run_id) const;
    Value submit(const std::string& body);
    Value enqueue(const Value& request, const Recipe& recipe, const std::string& key, const std::string& approved = {});
    Recipe effective(const Value& job) const;
    std::string binding(const std::string& snapshot, const std::string& request) const;
    std::string snapshot_path(const std::string& id) const { return directory_ + "/" + id + ".profile"; }
    std::shared_ptr<Resources> resources_;
    std::shared_ptr<publication::Research> publication_;
    std::string source_;
    std::vector<std::string> decisions_;
    Value cancel(const std::string& run_id, std::unique_lock<std::recursive_mutex>& lock);
    Value recover(const std::string& run_id, const Value& selector);
    Value unknown_call(const std::string& run_id, const std::string& body, bool decide);
    Value search(const std::string& body);
    std::string output(const std::string& run_id) const { return directory_ + "/" + run_id + ".output"; }

    Value config_;
    std::string directory_, policy_, recipe_sha256_, base_digest_;
    using Prepared = std::pair<Recipe, Value>;
    std::shared_ptr<const Prepared> prepare(const profiles::Plan&) const;
    // Only the last compiled plan. Authorization is always checked from live files.
    mutable std::mutex plans_;
    mutable std::string prepared_key_, prepared_snapshot_;
    mutable std::shared_ptr<const Prepared> prepared_;
    long long most_input_ = 0, most_result_ = 0;
    std::optional<Recipe> recipe_;
    Executor run_;
    ServiceWire* services_;
    Descriptor lock_;
    std::optional<corpus::CorpusConfig> store_;
    std::unique_ptr<corpus::Library> library_;  // for questions to it; each append opens its own
    std::mutex asking_, adding_;
    std::unique_ptr<DeliveryOutbox> outbox_;

    mutable std::recursive_mutex mu_;
    std::condition_variable_any changed_;
    std::map<std::string, Job> jobs_;
    std::deque<std::string> waiting_;
    std::set<std::string> reservations_, staged_returns_;
    long long retired_ = 0;
    bool storage_hold_ = false;
    bool draining_ = false, closing_ = false, cut_off_ = false;
    std::vector<std::thread> workers_;
};

}  // namespace ghn::research
