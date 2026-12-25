#include "standing.hpp"

#include <dirent.h>

#include <algorithm>
#include <set>

#include "schedule.hpp"
#include "util.hpp"

namespace ghn {

double next_run_after(const Spec& spec, double now) {
    std::set<std::string> schedules;
    for (const auto& site : spec.sites) schedules.insert(site.schedule.empty() ? spec.schedule : site.schedule);
    double first = 0;
    for (const auto& schedule : schedules) {
        const auto next = Cron::parse(schedule).next_after(now, spec.schedule_timezone);
        if (first == 0 || next < first) first = next;
    }
    return first;
}

void keep_due_sites(Spec& spec, double since, double now) {
    if (std::none_of(spec.sites.begin(), spec.sites.end(), [](const Site& site) { return !site.schedule.empty(); })) return;
    std::erase_if(spec.sites, [&](const Site& site) {
        const auto& schedule = site.schedule.empty() ? spec.schedule : site.schedule;
        return Cron::parse(schedule).next_after(since - 1, spec.schedule_timezone) > now;
    });
}

std::map<std::string, Spec> load_watch_folder(const std::string& directory,
                                              const std::function<void(const std::string&, const std::string&)>& refused) {
    std::vector<std::string> paths;
    if (DIR* folder = opendir(directory.c_str())) {
        while (const dirent* entry = readdir(folder))
            if (const std::string name = entry->d_name; ends_with(name, ".toml")) paths.push_back(directory + "/" + name);
        closedir(folder);
    }
    std::sort(paths.begin(), paths.end());
    std::map<std::string, Spec> watches;
    for (const auto& path : paths) {
        try {
            auto spec = load_spec_file(path);
            next_run_after(spec, now_seconds());  // a schedule that never comes is refused here, not in the loop
            watches.insert_or_assign(spec.watch_id, std::move(spec));
        } catch (const std::exception& e) {
            refused(path, e.what());
        }
    }
    return watches;
}

std::vector<json::Value> WatchBook::update(std::map<std::string, Spec> watches, double now) {
    std::vector<json::Value> lines;
    for (const auto& [id, spec] : watches) {
        const auto before = watches_.find(id);
        if (before != watches_.end() && before->second.digest == spec.digest) continue;
        next_[id] = next_run_after(spec, now);
        auto line = json::Value::object();
        line.set("watch_id", id);
        line.set("spec_sha256", spec.digest);
        line.set("next_run", utc_iso(next_[id]));
        lines.push_back(std::move(line));
    }
    std::erase_if(next_, [&](const auto& entry) { return !watches.contains(entry.first); });
    watches_ = std::move(watches);
    return lines;
}

std::vector<WatchBook::Fire> WatchBook::due(double now, const std::function<bool(const std::string&)>& running) {
    std::vector<Fire> fires;
    for (const auto& [id, spec] : watches_) {
        auto& at = next_[id];
        if (at > now || running(id)) continue;
        fires.push_back({spec, at});
        keep_due_sites(fires.back().spec, at, now);
        at = next_run_after(spec, now);
    }
    return fires;
}

}  // namespace ghn
