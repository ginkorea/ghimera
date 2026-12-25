// The deployment's decisions while the program runs. With --reload-decisions the files are read
// again before each run: a run keeps the decisions it started with, the next run gets the new
// ones, and files that do not load leave the ones in force.
#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"
#include "policy.hpp"

namespace ghn {

// A run in progress: what it may read, and the delivery receipts of its own items.
struct Flight {
    std::shared_ptr<const Decisions> decisions;
    json::Array batches;
    std::string kept;  // why the files on disk are not the decisions this run has
};

class DecisionBook {
public:
    DecisionBook(std::vector<std::string> paths, bool reload);  // throws when a file does not load

    std::shared_ptr<Flight> begin(const std::string& watch_id, const std::string& run_id);
    // The receipts, once the run's items are settled.
    json::Array end(const std::string& watch_id, const std::string& run_id);
    // Adds a receipt to the run that owns the items; false when that run is not in progress.
    bool credit(const std::string& watch_id, const std::string& run_id, const json::Value& batch);
    // What an item is checked against at delivery: the decisions of the run that read it while it
    // is in progress, else the latest. Runs with different decisions can share one delivery queue.
    std::shared_ptr<const Decisions> decisions_of(const std::string& watch_id, const std::string& run_id) const;

private:
    std::string refresh();
    std::vector<std::string> paths_;
    bool reload_;
    mutable std::mutex lock_;
    std::shared_ptr<const Decisions> latest_;
    std::string said_;
    std::map<std::pair<std::string, std::string>, std::shared_ptr<Flight>> flights_;
};

}  // namespace ghn
