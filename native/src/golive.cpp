#include "golive.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <filesystem>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <sstream>

#include "control.hpp"
#include "item.hpp"
#include "json.hpp"
#include "policy.hpp"
#include "running_api.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "spec.hpp"
#include "standing.hpp"
#include "try.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

namespace {

const char* kUsage =
    "ghimera-native golive CONFIG --specs DIR --decisions FILE [options]\n"
    "  Checks the config, reads a few pages of the site, and says what would be collected and what would change.\n"
    "  With --yes it then puts the config and its decision where the running collector looks. The collector is\n"
    "  never stopped, restarted or signalled: `serve` reads the folder every minute, `api` is handed the watch (--api).\n\n"
    "  --specs DIR        the folder the collector was started with\n"
    "  --decisions FILE   the decisions file the collector was started with (repeatable; a new decision goes into the first)\n"
    "  --api SOCKET       the collector runs as `api`: also register, change or take out the watch there\n"
    "  --api URL          the same through the service's port, like http://127.0.0.1:8123\n"
    "  --api-token NAME   the environment variable that holds the token of that port\n"
    "  --wait SECONDS     with --api: how long to wait for a run of a watch that is to change (300)\n"
    "  --decision FILE    a ghimera.decisions/1 file with the decision this site needs, if the live file has none\n"
    "  --yes              do it\n"
    "  --dry-run          only say what would change; no site is contacted\n"
    "  --replace WATCH    this watch is live already and may change\n"
    "  --anyway           go live although the trial found nothing on a site\n"
    "  --any-source       allow a record_source that is not one of the known names, as serve --any-source does\n"
    "  --undo WATCH       put back what the last golive of this watch replaced, or take the watch out (with --yes)\n"
    "  --page, --replay, --items, --worker, --search, --store, --tor-proxy, --test-server   as for `try`\n";

using Refused = GoliveRefused;

std::string many(size_t n, const std::string& one) { return std::to_string(n) + " " + one + (n == 1 ? "" : "s"); }

struct Live {
    std::string folder, file;                        // where a new decision is written
    std::vector<std::string> decision_files;
    std::map<std::string, std::string> text;         // each decisions file as it is now
    std::map<std::string, std::vector<std::string>> paths;  // watch id to the files that hold it
    std::map<std::string, Spec> watches;
    std::vector<std::string> unreadable;

    Decisions decisions(const std::string& first) const {
        Decisions all;
        for (const auto& path : decision_files) all.load_toml(path == file ? first : text.at(path), path);
        return all;
    }
};

std::string own_folder(const std::string& folder) {
    std::error_code error;
    const auto real = std::filesystem::canonical(folder, error).string();
    if (error || !std::filesystem::is_directory(real)) throw Refused("--specs " + folder + " is not a folder.");
    struct stat owner{};
    if (::stat(real.c_str(), &owner) != 0 || owner.st_uid != ::geteuid())
        throw Refused("The folder " + real + " belongs to another user. Run golive as the user the collector runs as.");
    return real;
}

Live look(const std::string& folder, const std::vector<std::string>& decision_files) {
    Live live;
    std::error_code error;
    live.folder = folder;
    for (const auto& path : decision_files) {
        const auto real = std::filesystem::canonical(path, error).string();
        if (error) throw Refused("The decisions file " + path + " can't be opened.");
        if (live.text.contains(real)) throw Refused("The decisions file " + path + " is named twice.");
        live.decision_files.push_back(real);
        live.text[real] = read_file(real);
    }
    live.file = live.decision_files.front();
    if (toml_to_json(live.text.at(live.file)).str("schema") == "ghimera.watch-robots/1")
        throw Refused("The first --decisions file is where a new decision goes, and " + live.file + " only holds the robots decision.");
    live.decisions(live.text.at(live.file));
    live.watches = load_watch_folder(live.folder, [&](const auto& path, const auto&) { live.unreadable.push_back(path); });
    for (const auto& entry : std::filesystem::directory_iterator(live.folder)) {
        if (entry.path().extension() != ".toml") continue;
        try { live.paths[load_spec_file(entry.path()).watch_id].push_back(entry.path()); }
        catch (const std::exception&) {}
    }
    return live;
}

std::set<std::string> asked_hosts(const Site& site) {
    std::set<std::string> hosts;
    for (const auto& seed : site.seeds)
        if (const auto host = url_host(seed.url); !host.empty()) hosts.insert(host);
    return hosts;
}

// Whose decision every site of a watch is read under: a line per site and host.
std::map<std::string, std::string> standing_of(const Spec& spec, const Decisions& decisions) {
    std::map<std::string, std::string> out;
    for (const auto& site : spec.sites) {
        auto hosts = asked_hosts(site);
        for (const auto& host : site.hosts) hosts.insert(starts_with(host, "*.") ? host.substr(2) : starts_with(host, ".") ? host.substr(1) : host);
        for (const auto& host : hosts) {
            const auto gate = decisions.gate(spec.record_source, host, site.terms_decision);
            out[site.site_id + " on " + host] = gate.ok ? gate.decision->id + "\n" + gate.override_label : gate.code;
        }
    }
    return out;
}

// The watches that would be read under other decisions than now.
std::vector<std::string> disturbed(const std::map<std::string, Spec>& watches, const Decisions& before, const Decisions& after,
                                   const std::string& except) {
    std::vector<std::string> out;
    for (const auto& [id, spec] : watches)
        if (id != except && standing_of(spec, before) != standing_of(spec, after)) out.push_back(id);
    return out;
}

std::string toml_value(const json::Value& value) {
    if (value.is_array()) {
        std::string list;
        for (const auto& one : value.as_array()) list += (list.empty() ? "" : ", ") + toml_value(one);
        return "[" + list + "]";
    }
    if (value.is_object()) throw Refused("A decision holds a table, which golive can't copy. Add it to the decisions file by hand.");
    return json::dump(value);
}

// The decisions of `offered` that this watch is read under and the live files don't have, as TOML to append.
std::string missing_decisions(const Spec& spec, const Live& live, const std::string& offered, std::vector<std::string>& added) {
    const auto raw = toml_to_json(offered);
    if (raw.has("robots"))
        throw Refused("The --decision file holds a [robots] table, which would apply to every site. Put it into the decisions file by hand.");
    Decisions fresh;
    fresh.load_toml(offered, "--decision");
    const auto now = live.decisions(live.text.at(live.file));
    std::string out;
    const auto* list = raw.find("decision");
    if (!list) throw Refused("The --decision file holds no decision.");
    for (const auto& one : list->as_array()) {
        const auto& decision = *fresh.find(one.str("id"));
        const bool used = std::any_of(spec.sites.begin(), spec.sites.end(), [&](const Site& site) {
            if (!decision.covers_source(spec.record_source)) return false;
            if (!site.terms_decision.empty()) return site.terms_decision == decision.id;
            const auto hosts = asked_hosts(site);
            return std::any_of(hosts.begin(), hosts.end(), [&](const auto& host) { return decision.covers_host(host); }) ||
                   std::any_of(site.hosts.begin(), site.hosts.end(), [&](const auto& host) { return decision.covers_host(host); });
        });
        if (!used) continue;
        if (decision.decision != "collect") throw Refused("Decision " + decision.id + " says not to collect. golive only adds leave to collect.");
        if (const auto* held = now.find(decision.id)) {
            const auto same = held->sources == decision.sources && held->hosts == decision.hosts && held->decision == decision.decision &&
                held->robots == decision.robots && held->robots_override_decision == decision.robots_override_decision &&
                held->max_rate == decision.max_rate && held->ua == decision.ua;
            if (!same) throw Refused("Decision " + decision.id + " is in the live file already and says something else. Change it there, or give this one another id.");
            continue;
        }
        added.push_back(decision.id);
        out += "\n# Added for " + spec.watch_id + " by ghimera-native golive.\n[[decision]]\n";
        static const Regex bare(R"(\A[A-Za-z0-9_-]+\z)");
        for (const auto& [key, value] : one.members()) out += (bare.search(key) ? key : json::dump(json::Value(key))) + " = " + toml_value(value) + "\n";
    }
    return out;
}

// What every golive of a watch replaced, newest last, in DIR/.golive/WATCH.json.
class History {
public:
    History(const std::string& folder, const std::string& watch) : folder_(folder + "/.golive"), path_(folder_ + "/" + watch + ".json") {
        steps_ = path_exists(path_) ? json::parse(read_file(path_)) : json::Value::array();
    }
    const std::string& path() const { return path_; }
    json::Value* last() {
        auto& all = steps_.as_array();
        const auto step = std::find_if(all.rbegin(), all.rend(), [](const auto& one) { return !one.has("undone_at"); });
        return step == all.rend() ? nullptr : &*step;
    }
    const json::Array& steps() const { return steps_.as_array(); }
    void restore(json::Array steps) { steps_ = std::move(steps); }
    void push(json::Value step) { steps_.push(std::move(step)); }
    void save() const {
        make_dirs(folder_, 0700);
        write_file_atomic(path_, json::dump(steps_) + "\n");
    }

private:
    std::string folder_, path_;
    json::Value steps_;
};

class OneAtATime {
public:
    explicit OneAtATime(const std::string& folder) {
        make_dirs(folder + "/.golive", 0700);
        fd_ = ::open((folder + "/.golive/lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0 || ::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            if (fd_ >= 0) ::close(fd_);
            throw Refused("Another golive is at work in this folder. Try again when it is done.");
        }
    }
    ~OneAtATime() { ::close(fd_); }
    OneAtATime(const OneAtATime&) = delete;
    OneAtATime& operator=(const OneAtATime&) = delete;

private:
    int fd_ = -1;
};

unsigned mode_of(const std::string& path, unsigned otherwise) {
    struct stat info{};
    return ::stat(path.c_str(), &info) == 0 ? info.st_mode & 0777 : otherwise;
}

void replace(const std::string& path, const std::string& expected, const std::string& next, unsigned mode) {
    if (path_exists(path) ? read_file(path) != expected : !expected.empty())
        throw Refused(path + " changed while golive was at work. Nothing more was written; look at it and try again.");
    write_file_atomic(path, next, mode);
}

// A time as a person reads it: in UTC, in the watch's own zone, and how long that is from now.
std::string moment(double at, const std::string& zone) {
    auto out = utc_iso(at).substr(0, 16) + " UTC";
    out[10] = ' ';
    if (zone != "UTC") out += " (" + utc_iso(at + static_cast<double>(zone_offset(zone, at))).substr(11, 5) + " in " + zone + ")";
    const auto minutes = static_cast<long>((at - now_seconds()) / 60) + 1;
    if (minutes <= 0) return out + ", which is now";
    return out + ", in about " + (minutes < 90 ? many(static_cast<size_t>(minutes), "minute") : minutes < 48 * 60 ? std::to_string((minutes + 30) / 60) + " hours" : std::to_string((minutes + 720) / 1440) + " days");
}

void read_times(const Spec& spec, double next, const char* which, std::ostream& out) {
    out << which << " read: " << moment(next, spec.schedule_timezone) << ".\n";
    if (spec.sites.size() < 2 || std::none_of(spec.sites.begin(), spec.sites.end(), [](const auto& site) { return !site.schedule.empty(); })) return;
    for (const auto& site : spec.sites) {
        auto one = spec;
        one.sites = {site};
        out << "  " << site.site_id << ": " << moment(next_run_after(one, now_seconds()), spec.schedule_timezone) << "\n";
    }
}

void pickup_words(std::ostream& out, bool api) {
    if (!api)
        out << "A collector run as `serve --specs` sees this within a minute, and the decision before its next run if it was\n"
               "started with --reload-decisions. One run as `api` needs the watch too: use --api SOCKET.\n";
    out << "The collector was not stopped, restarted or signalled.\n";
}

// Why the running service would not know the decision this config needs, or nothing.
std::string decision_unknown(const RunningApi& api, const Live& live, bool added) {
    if (api.reloads_decisions()) return {};
    const bool newer = std::any_of(live.decision_files.begin(), live.decision_files.end(), [&](const auto& path) {
        struct stat info{};
        return ::stat(path.c_str(), &info) != 0 || static_cast<double>(info.st_mtim.tv_sec) + static_cast<double>(info.st_mtim.tv_nsec) * 1e-9 >= api.started_at();
    });
    if (!added && !newer) return {};
    return std::string("The running service was started without --reload-decisions, so it reads its decisions only when it starts.\n") +
           (added ? "It would not know the new decision, and would read nothing of this site." : "The decisions changed since then, so it may not know the one for this site.") +
           "\ngolive does not restart it. Do this once, at a time that suits you: " + (added ? "add the decision to " + live.file + ",\n" : "") +
           "start the service again with --reload-decisions added to its command, and run golive again. After that, a new\ndecision needs no restart.";
}

// The version of a watch with this digest, from the folder or from what golive kept.
std::optional<Spec> version_of(const std::string& digest, const std::string& watch, const Live& live, const History& history) {
    if (const auto held = live.watches.find(watch); held != live.watches.end() && held->second.digest == digest) return held->second;
    for (const auto& step : history.steps())
        for (const auto* part : {"text", "previous"})
            try {
                if (const auto text = step.str(part); !text.empty())
                    if (auto spec = load_spec_toml(text); spec.digest == digest) return spec;
            } catch (const std::exception&) {}
    return std::nullopt;
}

// Ctrl-C while the service is being changed ends the wait, and things are put back first.
std::atomic<bool> g_interrupted{false};
class EndInOrder {
public:
    EndInOrder() {
        g_interrupted = false;
        struct sigaction action{};
        action.sa_handler = [](int) { g_interrupted = true; };
        for (size_t i = 0; i < before_.size(); ++i) ::sigaction(kSignals[i], &action, &before_[i]);
    }
    ~EndInOrder() { for (size_t i = 0; i < before_.size(); ++i) ::sigaction(kSignals[i], &before_[i], nullptr); }
    EndInOrder(const EndInOrder&) = delete;
    EndInOrder& operator=(const EndInOrder&) = delete;

private:
    static constexpr std::array kSignals{SIGINT, SIGTERM, SIGHUP};
    std::array<struct sigaction, 3> before_{};
};

void show_trial(const std::vector<SiteTrial>& trials, std::ostream& out) {
    for (const auto& trial : trials) {
        out << "\n  " << trial.site_id << ": ";
        if (!trial.items && !trial.threads) out << "nothing";
        else {
            if (trial.threads) out << many(trial.threads, "thread") << " with " << many(trial.comments, "comment");
            if (trial.threads && trial.items) out << ", ";
            if (trial.items) out << many(trial.items, "item");
            if (!trial.threads) out << ", " << many(trial.comments, "comment");
            if (!trial.newest.empty()) out << "; dates " << trial.oldest << (trial.oldest == trial.newest ? "" : " to " + trial.newest);
            if (trial.undated) out << "; " << trial.undated << " without a date";
        }
        out << "\n";
        for (const auto& [why, times] : trial.refused) out << "    refused" << (times > 1 ? " " + std::to_string(times) + " times" : "") << ": " << why << "\n";
        for (const auto& line : trial.look) out << "    to look at: " << line << "\n";
    }
    out << "\n";
}

// What taking back a step does to the files.
struct TakeBack {
    std::string path, now, before, file, leave;  // `file`: the decisions file without the step's decision
    bool was_there = false, decision = false;

    void config() const {
        if (was_there) { if (now != before) replace(path, now, before, mode_of(path, 0600)); }
        else if (!now.empty() && ::unlink(path.c_str()) != 0) throw std::runtime_error("cannot take " + path + " out");
    }
    void decisions(const Live& live) const {
        if (decision) replace(live.file, live.text.at(live.file), file, mode_of(live.file, 0600));
    }
};

TakeBack take_back(const json::Value& step, const std::string& watch, const Live& live, const std::string& kept) {
    TakeBack back;
    back.path = step.str("file");
    back.before = step.str("previous");
    back.was_there = step.find("previous")->is_string();
    back.now = path_exists(back.path) ? read_file(back.path) : "";
    if (back.now != step.str("text") && back.now != back.before)
        throw Refused(back.path + " was changed by someone else since. Look at it first: what golive wrote and what was there before are in " + kept + ".");
    back.file = live.text.at(live.file);
    const auto block = step.str("decision_text");
    if (block.empty()) return back;
    const auto at = back.file.find(block);
    auto rest = live.watches;
    rest.erase(watch);
    if (back.was_there) rest.insert_or_assign(watch, load_spec_toml(back.before));
    if (step.str("decisions_file") != live.file) back.leave = "it is in " + step.str("decisions_file") + ", which is not the file named here";
    else if (at == std::string::npos) back.leave = "it is no longer there as it was written";
    else {
        auto without = back.file;
        without.erase(at, block.size());
        if (const auto others = disturbed(rest, live.decisions(back.file), live.decisions(without), ""); !others.empty())
            back.leave = join(others, ", ") + (others.size() == 1 ? " is" : " are") + " read under it";
        else { back.file = std::move(without); back.decision = true; }
    }
    return back;
}

int undo(const std::string& watch, const Live& live, bool yes, std::ostream& out, RunningApi* api, const RunningApi::Patience& patience) {
    History history(live.folder, watch);
    auto* step = history.last();
    if (!step) throw Refused("golive has put no change of " + watch + " into this folder that is still there.");
    const auto* service = step->find("service");
    if (service && !api)
        throw Refused("This watch went live through the running service at " + service->str("address") + ". Name it with --api, so that it is taken back there too.");
    if (api && !service)
        throw Refused("The last golive of " + watch + " did not go through a running service, so there is nothing to take back in one. Leave out --api.");
    const auto back = take_back(*step, watch, live, history.path());
    HeldWatch there, previous;
    if (api) {
        api->check_place(nullptr, live.folder, live.decision_files);
        there = api->find(watch);
        previous = HeldWatch::from(*service->find("previous"));
        if (there.live() && there.digest != step->str("spec_sha256") && there.digest != previous.digest)
            throw Refused("The running service reads another version of " + watch + " than golive gave it, so somebody changed it since. Look at it first:\n" + api->curl("/v1/collections/" + there.collection));
    }
    const bool goes_back = previous.live() && (there.digest != previous.digest || there.state != previous.state);
    if (yes) {
        const auto on_disk = [&](const auto& change) {
            try { change(); }
            catch (const std::exception& e) {
                if (!api) throw;
                throw Refused("The running service is as it should be now, but a file is not: " + std::string(e.what()) + "\nPut that right and run the same command again.");
            }
        };
        if (api && !previous.live() && there.live()) api->take_out(there);
        const auto mode = mode_of(back.path, 0600);
        if (goes_back) back.config();
        else on_disk([&] { back.config(); });
        if (goes_back) try {
            EndInOrder hold;
            if (service->find("outlets")->as_bool() && there.live()) api->refresh(there, previous.digest, std::filesystem::path(back.path).stem());
            else {
                there.configuration = previous.configuration;
                api->change(there, previous.revision, previous.digest, previous.state == "paused", patience);
            }
        } catch (const std::exception& e) {
            if (!back.now.empty()) write_file_atomic(back.path, back.now, mode);
            throw Refused(std::string(e.what()) + "\nThe files are as they were, too.");
        }
        on_disk([&] { back.decisions(live); });
        step->set("undone_at", utc_iso(now_seconds()));
        history.save();
    }
    const char* would = yes ? "" : "Would ";
    if (back.was_there) out << would << (yes ? "Put back " : "put back ") << "the version of " << watch << " from before " << step->str("at") << " in " << back.path << ".\n";
    else out << would << (yes ? "Took " : "take ") << watch << " out of " << live.folder << ". " << (yes && !previous.live() ? "It gets no further runs; one in progress finishes." : "") << "\n";
    if (goes_back) out << would << (yes ? "Handed" : "hand") << " the version from before back to the running service at " << api->address() << ".\n";
    else if (api && !previous.live()) out << would << (yes ? "Took" : "take") << " it out of the running service at " << api->address() << (there.live() ? "" : ", where it is stopped already") << ".\n";
    else if (api) out << "The running service goes on with the version it had before.\n";
    if (back.decision) out << would << (yes ? "Took" : "take") << " its decision out of " << live.file << ".\n";
    if (!back.leave.empty()) out << "The decision that came with it stays: " << back.leave << ".\n";
    if (!yes) { out << "Nothing was changed. Add --yes to do it.\n"; return 0; }
    out << "What was taken out is kept in " << history.path() << ".\n";
    pickup_words(out, api);
    return 0;
}

}  // namespace

static int golive(const std::vector<std::string>& arguments, std::ostream& out) {
    std::string config, specs, decision_file, may_replace, undo_watch, api_address, api_token;
    RunningApi::Patience patience{300, [] { return g_interrupted.load(); }, [&out](const std::string& line) { out << line << std::endl; }};
    std::vector<std::string> decision_files, trial_options;
    bool yes = false, dry = false, anyway = false, saved = false;
    for (size_t i = 0; i < arguments.size(); ++i) {
        const auto& a = arguments[i];
        const auto next = [&]() -> const std::string& {
            if (i + 1 >= arguments.size()) throw Refused(a + " needs a value.");
            return arguments[++i];
        };
        if (a == "--help" || a == "-h") { out << kUsage; return 0; }
        else if (a == "--specs") specs = next();
        else if (a == "--decisions") decision_files.push_back(next());
        else if (a == "--decision") decision_file = next();
        else if (a == "--replace") may_replace = next();
        else if (a == "--undo") undo_watch = next();
        else if (a == "--api") api_address = next();
        else if (a == "--api-token") api_token = next();
        else if (a == "--wait") {
            const auto& value = next();
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), patience.seconds);
            if (error != std::errc{} || end != value.data() + value.size() || patience.seconds < 0 || patience.seconds > 86400) throw Refused("--wait is 0 to 86400 seconds.");
        }
        else if (a == "--yes") yes = true;
        else if (a == "--dry-run") dry = true;
        else if (a == "--anyway") anyway = true;
        else if (a == "--any-source") deliver_any_source();
        else if (a == "--page" || a == "--replay" || a == "--items" || a == "--worker" || a == "--search" || a == "--store" ||
                 a == "--tor-proxy" || a == "--test-server") {
            saved |= a == "--page" || a == "--replay";
            trial_options.insert(trial_options.end(), {a, next()});
        }
        else if (starts_with(a, "--")) throw Refused("unknown option " + a);
        else if (config.empty()) config = a;
        else throw Refused("golive takes one config at a time.");
    }
    if (yes && dry) throw Refused("--dry-run changes nothing, so it does not go with --yes.");
    if (specs.empty() || decision_files.empty() || config.empty() == undo_watch.empty()) { out << kUsage; return 2; }
    if (api_address.empty() && !api_token.empty()) throw Refused("--api-token goes with --api http://ADDRESS:PORT.");
    specs = own_folder(specs);
    std::optional<RunningApi> service;
    static const Regex name(R"(\A[A-Za-z0-9][A-Za-z0-9._-]{0,127}\z)");
    if (!undo_watch.empty()) {
        if (!name.search(undo_watch)) throw Refused("--undo names a watch by its watch_id.");
        std::optional<OneAtATime> lock;
        if (yes) lock.emplace(specs);
        if (!api_address.empty()) service.emplace(api_address, api_token);
        return undo(undo_watch, look(specs, decision_files), yes, out, service ? &*service : nullptr, patience);
    }

    // The file is read once: what is checked and tried is what goes live.
    const auto text = read_file(config);
    Spec spec;
    try {
        spec = load_spec_toml(text, config);
        next_run_after(spec, now_seconds());
    } catch (const std::exception& e) {
        throw Refused("This config can't be used yet: " + std::string(e.what()));
    }
    if (!name.search(spec.watch_id)) throw Refused("watch_id " + spec.watch_id + " can't name a file.");
    if (const auto why = undeliverable_source(spec.record_source); !why.empty()) throw Refused(why);
    std::optional<OneAtATime> lock;
    if (yes) lock.emplace(specs);
    const auto live = look(specs, decision_files);

    const auto held = live.paths.find(spec.watch_id);
    if (held != live.paths.end() && held->second.size() > 1)
        throw Refused(spec.watch_id + " is in more than one file of the folder (" + join(held->second, ", ") + "). Leave one of them there first.");
    const auto path = held == live.paths.end() ? live.folder + "/" + spec.watch_id + ".toml" : held->second.front();
    if (held == live.paths.end() && path_exists(path)) throw Refused(path + " is there already and holds something else, or does not load.");
    if (std::filesystem::is_symlink(path)) throw Refused(path + " is a link. Change the file it points to, or put a real file there.");
    const auto before = path_exists(path) ? std::optional(read_file(path)) : std::nullopt;
    const bool changes = held != live.paths.end() && live.watches.at(spec.watch_id).digest != spec.digest;
    if (!may_replace.empty() && may_replace != spec.watch_id) throw Refused("--replace names " + may_replace + ", but this config is " + spec.watch_id + ".");

    std::vector<std::string> added;
    const auto block = decision_file.empty() ? std::string{} : missing_decisions(spec, live, read_file(decision_file), added);
    auto file = live.text.at(live.file);
    if (!block.empty()) file += (file.empty() || file.back() == '\n' ? "" : "\n") + block;
    const auto appended = file.substr(live.text.at(live.file).size());
    const auto was = live.decisions(live.text.at(live.file)), now = live.decisions(file);
    std::vector<std::string> undecided;
    for (const auto& site : spec.sites)
        for (const auto& host : asked_hosts(site))
            if (const auto gate = now.gate(spec.record_source, host, site.terms_decision); !gate.ok) undecided.push_back(site.site_id + ": " + gate.detail);
    if (!undecided.empty())
        throw Refused("No decision lets the collector read this yet:\n  " + join(undecided, "\n  ") + "\nWrite one and name its file with --decision.");
    if (const auto others = disturbed(live.watches, was, now, spec.watch_id); !others.empty())
        throw Refused("The new decision would change how other live watches are read (" + join(others, ", ") + "). Make it cover only this site.");

    History history(live.folder, spec.watch_id);
    std::vector<std::string> notes;
    std::string blocked;
    HeldWatch there;
    const auto recipe = std::filesystem::path(path).stem().string();
    if (!api_address.empty()) {
        service.emplace(api_address, api_token);
        static const Regex segment(R"(\A[A-Za-z0-9][A-Za-z0-9_.-]{0,95}\z)");
        for (const auto& one : {spec.watch_id, recipe})
            if (!segment.search(one)) throw Refused("The running service takes no name like " + one + ": up to 96 letters, digits, '.', '_' and '-'.");
        notes = service->check_place(&spec, live.folder, live.decision_files);
        if (const auto* why = recipe_capability_refusal(spec, service->capabilities(), false))
            throw Refused("The running service was started without something this config needs (" + std::string(why) + ").");
        there = service->find(spec.watch_id);
        blocked = decision_unknown(*service, live, !block.empty());
        const auto* refreshes = service->capabilities().find("publisher_refresh");
        const bool outlets = there.live() && spec.edition_sites() == EditionSites::all && refreshes && refreshes->as_bool();
        if (!there.configuration.empty() && there.configured != spec.digest && !outlets)
            if (const auto had = version_of(there.configured, spec.watch_id, live, history); had && !standing_revision_allowed(*had, spec)) throw Refused(kFixedSites);
    }
    const bool in_place = before && *before == text && block.empty();
    if (in_place && (!service || (there.live() && there.digest == spec.digest))) {
        out << spec.watch_id << " is live already, exactly as in this file. Nothing to do. ";
        if (there.state == "paused") out << "It is paused in the running service.\n";
        else out << "Next read: " << moment(service ? there.next_run : next_run_after(spec, now_seconds()), spec.schedule_timezone) << ".\n";
        return 0;
    }
    if ((changes || (there.live() && there.digest != spec.digest)) && may_replace.empty())
        throw Refused(spec.watch_id + " is live already, and this config would change it. Say so by name if you mean to: --replace " + spec.watch_id);
    if (yes && !blocked.empty()) throw Refused(blocked);

    out << spec.title << " (" << spec.watch_id << ", writes " << spec.record_source << ")\n";
    bool empty = false;
    if (!dry) {
        const auto temporary = std::filesystem::temp_directory_path() / "ghimera-golive-XXXXXX";
        auto folder = temporary.string();
        if (!::mkdtemp(folder.data())) throw std::runtime_error("cannot make a temporary folder");
        struct Gone { std::string path; ~Gone() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } gone{folder};
        write_file_atomic(folder + "/config.toml", text);
        std::vector<std::string> trial{folder + "/config.toml"};
        size_t number = 0;
        for (const auto& one : live.decision_files) {
            const auto copy = folder + "/decisions-" + std::to_string(number++) + ".toml";
            write_file_atomic(copy, one == live.file ? file : live.text.at(one));
            trial.insert(trial.end(), {"--decisions", copy});
        }
        trial.insert(trial.end(), trial_options.begin(), trial_options.end());
        std::ostringstream details;
        std::vector<SiteTrial> trials;
        if (try_command(trial, details, &trials) == 2 || trials.empty()) throw Refused(details.str());
        out << (saved ? "Tried on saved pages:\n" : "Tried on the live site:\n");
        show_trial(trials, out);
        empty = std::any_of(trials.begin(), trials.end(), [](const auto& trial) { return !trial.items && !trial.threads; });
    }

    const auto say = [&](const char* done, const char* would) { return std::string(yes ? done : would); };
    std::set<std::string> sources;
    for (const auto& [id, other] : live.watches) {
        if (id == spec.watch_id) continue;
        sources.insert(other.record_source);
        for (const auto& site : spec.sites)
            for (const auto& host : asked_hosts(site))
                if (std::any_of(other.sites.begin(), other.sites.end(), [&](const auto& one) { return asked_hosts(one).contains(host); }))
                    notes.push_back("The live watch " + id + " reads " + host + " too.");
    }
    if (!service && !live.watches.empty() && !sources.contains(spec.record_source) && !changes)
        notes.push_back("No other live watch writes " + spec.record_source + ". If the collector was started with --allow-sources, that list must name it.");
    for (const auto& one : live.unreadable) notes.push_back(one + " in the folder does not load, so it is not running.");
    if (service && !block.empty()) {
        std::set<std::string> digests;
        for (const auto& [id, other] : live.watches) digests.insert(other.digest);
        if (const auto others = service->unlike(digests); !others.empty())
            notes.push_back("The running service reads versions of " + join(others, ", ") + " that are not in the folder, so golive can't tell whether the new decision changes how they are read.");
    }
    std::sort(notes.begin(), notes.end());
    notes.erase(std::unique(notes.begin(), notes.end()), notes.end());

    if (empty && yes && !anyway) {
        out << "Not done: the trial found nothing on at least one site, so nothing was changed. `ghimera-native try` shows more.\n"
               "If that is right for this site, add --anyway.\n";
        return 1;
    }
    const bool has_it = there.live() && there.digest == spec.digest;  // registered by hand; only the files are missing
    bool rests = there.state == "paused";
    if (yes) {
        // One that an earlier golive had paused when it was cut short was not paused by its owner.
        if (const auto* cut = history.last(); cut && rests)
            if (const auto* held = cut->find("service"); held && !held->find("outlets")->as_bool())
                if (const auto was_there = HeldWatch::from(*held->find("previous")); was_there.collection == there.collection) rests = was_there.state == "paused";
        auto step = json::Value::object();
        step.set("schema", "ghimera.golive/1");
        step.set("at", utc_iso(now_seconds()));
        step.set("file", path);
        step.set("text", text);
        step.set("spec_sha256", spec.digest);
        step.set("previous", before ? json::Value(*before) : json::Value());
        step.set("decisions_file", live.file);
        step.set("decision_text", appended);
        // A step that was cut short before the config went live is finished by this one.
        if (auto* cut = history.last(); cut && before.value_or("") == cut->str("previous") && cut->str("text") != before.value_or("")) {
            if (appended.empty()) step.set("decision_text", cut->str("decision_text"));
            cut->set("undone_at", step.str("at"));
        }
        const bool goes_on = in_place && history.last() && history.last()->str("text") == text;  // only the service is missing
        const auto kept = history.steps();
        if (!goes_on) history.push(std::move(step));
        if (service && !history.last()->has("service")) {
            auto held = json::Value::object();
            held.set("address", service->address());
            held.set("previous", there.record());
            held.set("outlets", false);
            history.last()->set("service", std::move(held));
        }
        history.save();
        // The decision first: a config the collector sees must already have one.
        if (!appended.empty()) replace(live.file, live.text.at(live.file), file, mode_of(live.file, 0600));
        const auto beside = live.paths.empty() ? 0600u : mode_of(live.paths.begin()->second.front(), 0600);
        if (!before || *before != text) replace(path, before.value_or(""), text, mode_of(path, beside));
        const auto after = look(specs, decision_files);
        if (const auto found = after.watches.find(spec.watch_id); found == after.watches.end() || found->second.digest != spec.digest)
            throw std::runtime_error("the folder does not show " + spec.watch_id + " as it was written; look at " + path);
        bool outlets = false;
        if (service && !has_it) try {
            EndInOrder hold;
            there = service->put(there, spec, recipe, rests, patience, outlets);
        } catch (const std::exception& e) {
            const std::string why = e.what();
            std::string left;
            try {
                if (in_place) history.restore(kept);
                else {
                    const auto back = take_back(*history.last(), spec.watch_id, after, history.path());
                    back.config();
                    back.decisions(after);
                    if (!back.leave.empty()) left = " The decision stays in the file: " + back.leave + ".";
                    auto& step = *history.last();
                    step.set("undone_at", utc_iso(now_seconds()));
                    step.set("undone_because", why);
                }
                history.save();
            } catch (const std::exception& worse) {
                throw Refused(why + "\nThe files could not be put back: " + worse.what());
            }
            throw Refused(why + (in_place ? "\nThe files were in place before, and stay." : "\nThe files are as they were before.") + left);
        }
        if (outlets) {
            history.last()->find("service")->set("outlets", true);
            history.save();
        }
    }
    if (!appended.empty()) out << say("Added", "Would add") << " decision " << join(added, ", ") << " to " << live.file << ".\n";
    if (!before) out << say("Put", "Would put") << " the config into " << path << ".\n";
    else if (*before != text) out << say("Replaced", "Would replace") << " the live config " << path << (yes ? "; the one before is kept" : "") << ".\n";
    const bool replaces = service && history.last() && history.last()->has("service") && yes ? !history.last()->find("service")->find("previous")->is_null() : there.live();
    if (service && has_it) out << "The running service has this version already, and goes on with it.\n";
    else if (service && !yes) out << "Would " << (replaces ? "hand the new version to" : "register it with") << " the running service at " << service->address() << ".\n";
    else if (service) {
        out << (replaces ? "The running service reads the new version now" : "The running service has it now") << " (" << service->address() << ", collection " << there.collection << ", digest " << there.digest.substr(0, 12) << ").\n";
        if (there.pending) out << "A run in progress still ends with the version from before.\n";
    }
    if (rests) out << "It is paused in the running service, and stays so: nothing is read until it is resumed there.\n";
    else read_times(spec, service && yes ? there.next_run : next_run_after(spec, now_seconds()), yes ? replaces || changes ? "Next" : "First" : "Once it is live, first", out);
    if (service && yes) out << "If the collector is busy then, the site waits for its turn.\n";
    for (const auto& note : notes) out << "Note: " << note << "\n";
    if (!yes) {
        out << (blocked.empty() ? "Nothing was changed. Add --yes to do it.\n" : "Nothing was changed, and with --yes it would be refused:\n" + blocked + "\n");
        return blocked.empty() ? 0 : 1;
    }
    pickup_words(out, service.has_value());
    if (service) out << "To look at its runs: " << service->curl("/v1/collections/" + there.collection + "/runs") << "\n";
    out << "To take it back: ghimera-native golive --undo " << spec.watch_id << " --specs " << specs;
    for (const auto& one : decision_files) out << " --decisions " << one;
    out << (service ? " " + service->option() : "") << " --yes\n";
    return 0;
}

int golive_command(const std::vector<std::string>& arguments, std::ostream& out) {
    try {
        return golive(arguments, out);
    } catch (const Refused& e) {
        out << "Not done: " << e.what() << "\n";
        return 1;
    }
}

}  // namespace ghn
