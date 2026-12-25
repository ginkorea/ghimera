// golive's side of a running `ghimera-native api`: finds a watch there, puts one in, changes it or takes
// it out, all through the collection API. The service itself is never restarted, stopped or signalled.
#pragma once
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"
#include "service.hpp"
#include "spec.hpp"

namespace ghn {

struct GoliveRefused : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// What the service holds of one standing watch.
struct HeldWatch {
    std::string configuration, configured;                      // its id there and the last digest registered, also after a stop
    std::string collection, revision, digest, state;            // of the one that is live
    std::string ending;                                         // one that was stopped and whose last run goes on
    double next_run = 0;
    bool pending = false;                                       // takes effect when the run in progress ends
    bool live() const { return !collection.empty(); }
    json::Value record() const;                                 // null when none is live
    static HeldWatch from(const json::Value& record);
};

class RunningApi {
public:
    struct Patience {
        int seconds = 300;                                      // for a run in progress to end
        std::function<bool()> stopped;
        std::function<void(const std::string&)> say;
    };

    // `address` is the service's Unix socket, or http://ADDRESS:PORT with the variable that holds its token.
    RunningApi(const std::string& address, const std::string& token_variable);

    const std::string& address() const { return address_; }
    std::string option() const;                                 // --api ... as a person types it
    std::string curl(const std::string& path) const;
    const json::Value& capabilities() const { return capabilities_; }
    // Refuses when the service was started with another folder, other decisions or without this record source.
    // What it does not say comes back as a note.
    std::vector<std::string> check_place(const Spec* spec, const std::string& folder, const std::vector<std::string>& decision_files);
    bool reloads_decisions() const;
    double started_at() const { return started_at_; }

    HeldWatch find(const std::string& watch);
    // The live watches it runs in a version that is not among `digests`; `find` has read the list.
    std::vector<std::string> unlike(const std::set<std::string>& digests) const;

    // Each returns what the service then shows, or throws with things as they were, or saying what is not.
    HeldWatch put(HeldWatch there, const Spec& spec, const std::string& recipe, bool paused, const Patience& patience, bool& outlets);
    HeldWatch change(const HeldWatch& there, const std::string& revision, const std::string& digest, bool paused, const Patience& patience);
    HeldWatch refresh(const HeldWatch& there, const std::string& digest, const std::string& recipe);
    void take_out(const HeldWatch& there);

private:
    struct Reply {
        int status = 0;
        json::Value body;
    };
    Reply ask(const std::string& method, const std::string& path, const json::Value& body = {}, const std::string& query = {});
    json::Value get(const std::string& path);
    std::vector<json::Value> list(const std::string& path);
    HeldWatch shown(const json::Value& collection);
    json::Value act(const std::string& collection, const std::string& verb);
    std::string start(const std::string& configuration, const std::string& revision);
    void rest(const HeldWatch& there, const Patience& patience, bool& touched);
    std::string key();

    CurlServiceWire wire_;
    ServicePolicy policy_;
    std::string address_, base_;
    json::Value capabilities_, collector_;
    double started_at_ = 0;
    long long pid_ = 0;
    std::vector<json::Value> configurations_;
    std::map<std::string, std::string> running_;                // digest to watch, of all that are live
    long long keys_ = 0;
};

// The part of a config the service won't change on a watch it has read before.
extern const char* const kFixedSites;

}  // namespace ghn
