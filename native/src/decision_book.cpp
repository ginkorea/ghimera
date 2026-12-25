#include "decision_book.hpp"

#include <iostream>

namespace ghn {

namespace {

std::shared_ptr<const Decisions> load(const std::vector<std::string>& paths) {
    auto decisions = std::make_shared<Decisions>();
    for (const auto& path : paths) decisions->load_file(path);
    return decisions;
}

}  // namespace

DecisionBook::DecisionBook(std::vector<std::string> paths, bool reload)
    : paths_(std::move(paths)), reload_(reload), latest_(load(paths_)) {}

std::string DecisionBook::refresh() {
    std::string problem;
    try { latest_ = load(paths_); }
    catch (const std::exception& e) { problem = e.what(); }
    if (problem != said_) {
        std::cerr << (problem.empty() ? "The decisions files load again.\n"
                                      : "The decisions files do not load, so the ones in force stay: " + problem + "\n");
        said_ = problem;
    }
    return problem;
}

std::shared_ptr<Flight> DecisionBook::begin(const std::string& watch_id, const std::string& run_id) {
    std::lock_guard<std::mutex> guard(lock_);
    auto flight = std::make_shared<Flight>();
    if (reload_) flight->kept = refresh();
    flight->decisions = latest_;
    flights_.insert_or_assign({watch_id, run_id}, flight);
    return flight;
}

json::Array DecisionBook::end(const std::string& watch_id, const std::string& run_id) {
    std::lock_guard<std::mutex> guard(lock_);
    const auto found = flights_.find({watch_id, run_id});
    if (found == flights_.end()) return {};
    auto batches = std::move(found->second->batches);
    flights_.erase(found);
    return batches;
}

bool DecisionBook::credit(const std::string& watch_id, const std::string& run_id, const json::Value& batch) {
    std::lock_guard<std::mutex> guard(lock_);
    const auto found = flights_.find({watch_id, run_id});
    if (found == flights_.end()) return false;
    found->second->batches.push_back(batch);
    return true;
}

std::shared_ptr<const Decisions> DecisionBook::decisions_of(const std::string& watch_id, const std::string& run_id) const {
    std::lock_guard<std::mutex> guard(lock_);
    const auto found = flights_.find({watch_id, run_id});
    return found == flights_.end() ? latest_ : found->second->decisions;
}

}  // namespace ghn
