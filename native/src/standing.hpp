// When standing watches run: a watch file's schedule, the schedules its sites may have of their
// own, and the times `serve` keeps for the files in its folder (port of ghimera.watch_command._serve).
#pragma once
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"

namespace ghn {

// The first time after `now` at which any site of the watch is to be read.
double next_run_after(const Spec& spec, double now);
// Leaves the sites whose own time fell between `since` (the run's scheduled time) and `now`.
void keep_due_sites(Spec& spec, double since, double now);

// Every *.toml in a folder by watch_id, the last path winning. A file that does not load is
// passed to `refused` and left out.
std::map<std::string, Spec> load_watch_folder(const std::string& directory,
                                              const std::function<void(const std::string& path, const std::string& why)>& refused);

class WatchBook {
public:
    struct Fire {
        Spec spec;
        double at = 0;
    };

    // Takes what the folder holds now. A new or changed watch gets its next time from its present
    // schedule, one that is gone is forgotten; returns a line for each time that was set.
    std::vector<json::Value> update(std::map<std::string, Spec> watches, double now);
    // The watches to start now. One that is still running keeps its time until it is free.
    std::vector<Fire> due(double now, const std::function<bool(const std::string& watch_id)>& running);
    const std::map<std::string, Spec>& watches() const { return watches_; }

private:
    std::map<std::string, Spec> watches_;
    std::map<std::string, double> next_;
};

}  // namespace ghn
