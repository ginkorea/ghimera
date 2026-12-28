#include "running_api.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <thread>

#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;
using Refused = GoliveRefused;

const char* const kFixedSites =
    "The running service keeps its place in each site, so on a watch it has had before it changes the watch's schedule, pace,\n"
    "limits and title, but not its sites or how they are read. Give this config a new watch_id and put that live; then take the\n"
    "old watch out. What the old one delivered comes once more, under the new name.";

namespace {

Value object(std::initializer_list<std::pair<const char*, Value>> fields) {
    auto out = Value::object();
    for (const auto& [name, value] : fields) out.set(name, value);
    return out;
}

bool yes(const Value& table, const char* name) {
    const auto* value = table.find(name);
    return value && value->is_bool() && value->as_bool();
}

double number(const Value& table, const char* name) {
    const auto* value = table.find(name);
    return value && value->is_number() ? value->as_number() : 0;
}

[[noreturn]] void refused(const Value& reply) {
    const auto code = reply.str("error", "no reason given");
    std::string why = code;
    if (code == "source_not_allowed") why = "its --allow-sources does not name this config's record_source";
    else if (code == "invalid_recipe") why = "it can't read this config from its folder. It was started with another --specs, or is older than a setting used here";
    else if (code == "standing_revision_requires_backfill") throw Refused(kFixedSites);
    else if (code == "document_policy_unavailable" || starts_with(code, "recipe_requires_")) why = "it was started without something this config needs (" + code + ")";
    else if (code == "standing_already_active_or_owned") why = "it reads this watch already, under another configuration";
    else if (code == "revision_conflict") why = "somebody else changed this watch just now";
    throw Refused("The running service refused: " + why + ".");
}

}  // namespace

Value HeldWatch::record() const {
    if (!live()) return {};
    return object({{"configuration_id", configuration}, {"collection_id", collection}, {"revision", revision}, {"spec_sha256", digest}, {"state", state}});
}

HeldWatch HeldWatch::from(const Value& record) {
    HeldWatch held;
    held.configuration = record.str("configuration_id");
    held.collection = record.str("collection_id");
    held.revision = record.str("revision");
    held.digest = record.str("spec_sha256");
    held.state = record.str("state");
    return held;
}

RunningApi::RunningApi(const std::string& address, const std::string& token_variable) {
    policy_.timeout_seconds = 30;
    policy_.allow_plaintext = true;
    if (starts_with(address, "http://")) {
        static const Regex plain(R"(\Ahttp://[^/?#@]+:[0-9]{1,5}/?\z)"), variable(R"(\A[A-Za-z_][A-Za-z0-9_]*\z)");
        if (!plain.search(address)) throw Refused("--api takes the service's Unix socket, or its port like http://127.0.0.1:8123.");
        if (!variable.search(token_variable))
            throw Refused("The service's port asks for a token: name the environment variable that holds it with --api-token, never the token itself.");
        address_ = base_ = ends_with(address, "/") ? address.substr(0, address.size() - 1) : address;
        policy_.approved_addresses = {url_split(address_).hostname()};
        policy_.gateway_shared = policy_.allow_plaintext_credentials = true;
        policy_.authorization = "bearer";
        policy_.credential_env = {token_variable};
        policy_.endpoint = base_;
        try { policy_.check(); }
        catch (const std::exception&) { throw Refused("--api " + address_ + " is not a loopback or private address. The token goes nowhere else."); }
    } else {
        if (!token_variable.empty()) throw Refused("--api-token goes with the service's port; its Unix socket takes no token.");
        std::error_code error;
        address_ = std::filesystem::absolute(address, error).string();
        if (!std::filesystem::is_socket(address_, error)) throw Refused("--api " + address + " is not a socket. The service makes it when it starts, where its --socket says.");
        policy_.unix_socket = address_;
        policy_.approved_addresses = {"127.0.0.1"};
        base_ = "http://127.0.0.1";
    }
    capabilities_ = get("/v1/capabilities");
    if (capabilities_.str("api") != "ghimera.collection/1") throw Refused("What answers at " + address_ + " is not this collector's service.");
    if (const auto manifest = ask("GET", "/manifest"); manifest.status == 200)  // older services have none
        if (const auto* collector = manifest.body.find("collector")) collector_ = *collector;
    const auto metrics = ask("GET", "/v1/metrics");
    if (const auto* process = metrics.body.find("process")) {
        started_at_ = number(*process, "started_at");
        pid_ = process->integer("pid");
    }
}

std::string RunningApi::option() const {
    return "--api " + address_ + (policy_.credential_env.empty() ? "" : " --api-token " + policy_.credential_env.front());
}

std::string RunningApi::curl(const std::string& path) const {
    if (!policy_.unix_socket.empty()) return "curl --unix-socket " + address_ + " http://localhost" + path;
    return "curl -H \"Authorization: Bearer $" + policy_.credential_env.front() + "\" " + base_ + path;
}

RunningApi::Reply RunningApi::ask(const std::string& method, const std::string& path, const Value& body, const std::string& query) {
    auto policy = policy_;
    policy.endpoint = base_ + path;
    ServiceRequest request;
    request.method = method;
    request.query = query;
    if (!body.is_null()) request.body = json::dump(body);
    // Asked twice when no answer came: every call that changes something carries a key or says the same thing again.
    for (int tries = 0;; ++tries) {
        std::string why;
        try {
            const auto response = wire_.send(policy, request);
            if (response.status == 401) throw Refused("The service at " + address_ + " does not accept the token in $" + policy.credential_env.front() + ".");
            if (response.status != 503) return {response.status, json::parse(response.body)};
            why = "it is stopping, or busy";
        } catch (const ServiceError& e) {
            why = e.what();
            if (!e.transient()) tries = 1;
        }
        if (tries) throw Refused("No answer from the collector's service at " + address_ + ": " + why + ".");
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

Value RunningApi::get(const std::string& path) {
    auto reply = ask("GET", path);
    if (reply.status != 200) refused(reply.body);
    return std::move(reply.body);
}

std::vector<Value> RunningApi::list(const std::string& path) {
    std::vector<Value> rows;
    for (std::string after;;) {
        const auto page = ask("GET", path, {}, after.empty() ? "" : "after=" + after);
        if (page.status != 200) refused(page.body);
        for (const auto& row : page.body.find("items")->as_array()) rows.push_back(row);
        after = page.body.str("next");
        if (after.empty()) return rows;
    }
}

bool RunningApi::reloads_decisions() const {
    // A service without the manifest says it by offering what needs it.
    return collector_.is_object() && collector_.has("reload_decisions") ? yes(collector_, "reload_decisions") : yes(capabilities_, "publisher_refresh");
}

std::vector<std::string> RunningApi::check_place(const Spec* spec, const std::string& folder, const std::vector<std::string>& decision_files) {
    const auto files = join(decision_files, " and ");
    const auto unsure = "Check by hand that the running service was started with --specs " + folder + " and --decisions " + files + ": it does not say.";
    if (!collector_.is_object() || !collector_.has("specs")) return {unsure};
    const auto real = [&](const std::string& path) {
        std::error_code error;
        const std::filesystem::path start = path.front() == '/' ? std::filesystem::path() : std::filesystem::path("/proc/" + std::to_string(pid_) + "/cwd");
        const auto found = std::filesystem::canonical(start / path, error).string();
        return error ? std::string{} : found;
    };
    const auto specs = real(collector_.str("specs"));
    std::set<std::string> theirs;
    for (const auto& path : collector_.find("decisions")->as_array()) theirs.insert(real(path.as_string()));
    if (!specs.empty() && specs != folder) throw Refused("The running service reads the folder " + specs + ", not " + folder + ". Name that one with --specs.");
    if (!theirs.contains("") && theirs != std::set<std::string>(decision_files.begin(), decision_files.end()))
        throw Refused("The running service reads its decisions from " + join({theirs.begin(), theirs.end()}, " and ") + ". Name exactly these with --decisions.");
    if (const auto* allowed = collector_.find("allow_sources"); spec && allowed && allowed->size()) {
        const auto& names = allowed->as_array();
        if (std::find(names.begin(), names.end(), Value(spec->record_source)) == names.end())
            throw Refused("The running service was started with an --allow-sources that does not name " + spec->record_source + ", so it won't run this config.");
    }
    return specs.empty() || theirs.contains("") ? std::vector<std::string>{unsure} : std::vector<std::string>{};
}

HeldWatch RunningApi::shown(const Value& collection) {
    HeldWatch held;
    held.collection = collection.str("id");
    held.configuration = collection.str("configuration_id");
    held.state = collection.str("state");
    held.revision = collection.str("revision");
    held.digest = collection.str("spec_sha256");
    held.next_run = number(collection, "next_run_at");
    if (const auto next = collection.str("pending_revision"); !next.empty()) {
        held.pending = true;
        held.revision = next;
        held.digest = get("/v1/configurations/" + held.configuration + "/revisions/" + next).str("spec_sha256");
    }
    return held;
}

HeldWatch RunningApi::find(const std::string& watch) {
    configurations_ = list("/v1/configurations");
    running_.clear();
    std::map<std::string, const Value*> standing;
    for (const auto& one : configurations_)
        if (one.str("mode") == "standing") standing[one.str("id")] = &one;
    HeldWatch held;
    for (const auto& collection : list("/v1/collections")) {
        const auto config = standing.find(collection.str("configuration_id"));
        if (collection.str("mode") != "standing" || config == standing.end()) continue;
        const auto name = config->second->str("watch_id");
        const bool stopped = collection.str("state") == "stopped";
        if (!stopped) running_[collection.str("spec_sha256")] = name;
        if (name != watch) continue;
        if (!stopped) {
            auto now = shown(collection);
            now.ending = held.ending;
            held = std::move(now);
        } else if (!collection.str("active_run").empty()) {
            held.ending = collection.str("id");
        }
        held.configuration = config->first;
        held.configured = config->second->str("spec_sha256");
    }
    return held;
}

std::vector<std::string> RunningApi::unlike(const std::set<std::string>& digests) const {
    std::vector<std::string> names;
    for (const auto& [digest, watch] : running_)
        if (!digests.contains(digest)) names.push_back(watch);
    std::sort(names.begin(), names.end());
    return names;
}

std::string RunningApi::key() {
    return "golive-" + sha256_hex(std::to_string(now_seconds()) + "/" + std::to_string(::getpid()) + "/" + std::to_string(++keys_)).substr(0, 32);
}

Value RunningApi::act(const std::string& collection, const std::string& verb) {
    auto reply = ask("POST", "/v1/collections/" + collection + "/actions", object({{"action", verb}, {"idempotency_key", key()}}));
    if (reply.status != 202) refused(reply.body);
    return std::move(reply.body);
}

std::string RunningApi::start(const std::string& configuration, const std::string& revision) {
    const auto reply = ask("POST", "/v1/collections", object({{"configuration_id", configuration}, {"revision", revision}, {"idempotency_key", key()}}));
    if (reply.status != 202) refused(reply.body);
    return reply.body.str("id");
}

// Leaves the watch paused with no run of its own in progress. A pause can be taken back, a stop can't.
void RunningApi::rest(const HeldWatch& there, const Patience& patience, bool& touched) {
    const auto id = there.live() ? there.collection : there.ending;
    const double until = now_seconds() + patience.seconds;
    bool said = false;
    for (;;) {
        const auto now = get("/v1/collections/" + id);
        const auto state = now.str("state"), run = now.str("active_run");
        if (state != (there.live() ? touched ? "paused" : there.state : "stopped")) throw Refused("Somebody else changed this watch in the running service just now (it is " + state + "). Look at it and try again.");
        const bool resting = !there.live() || state == "paused";
        if (run.empty() && resting) return;
        // A run that only waits for its turn would be thrown away by a pause.
        if (!resting && (run.empty() || get("/v1/collections/" + id + "/runs/" + run).str("state") != "queued")) {
            touched = true;
            act(id, "pause");
            continue;
        }
        const bool stopped = patience.stopped && patience.stopped();
        if (stopped || now_seconds() >= until)
            throw Refused(stopped ? "Stopped as you asked while a run was in progress." :
                "A run of this watch is still in progress after " + std::to_string(patience.seconds) + " seconds. Try again later, or give it longer with --wait SECONDS.");
        if (!said && patience.say) patience.say("A run of this watch is in progress. Waiting for it to end, at most " + std::to_string(patience.seconds) + " seconds.");
        said = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

HeldWatch RunningApi::change(const HeldWatch& there, const std::string& revision, const std::string& digest, bool paused, const Patience& patience) {
    std::string started;
    bool touched = false;
    const auto begin = [&](const std::string& wanted, bool rests) {
        started = start(there.configuration, wanted);
        if (rests) act(started, "pause");
    };
    try {
        if (there.live() || !there.ending.empty()) rest(there, patience, touched);
        touched = there.live();
        if (there.live()) act(there.collection, "stop");
        begin(revision, paused);
        const auto now = shown(get("/v1/collections/" + started));
        if (now.digest != digest || now.state != (paused ? "paused" : "active")) throw Refused("The running service does not show the watch as it was handed over.");
        return now;
    } catch (const std::exception& e) {
        const std::string why = e.what();
        try {
            if (!started.empty()) act(started, "stop");
            if (!touched) throw Refused(why);
            const bool rested = there.state == "paused";
            if (get("/v1/collections/" + there.collection).str("state") == "stopped") begin(there.revision, rested);
            else if (!rested) act(there.collection, "resume");
        } catch (const std::exception& worse) {
            if (!touched) throw Refused(why);
            throw Refused(why + "\nThe version from before could not be started again either: " + worse.what() +
                          "\nThe service may NOT be reading this watch now. Run the same command again when it answers.");
        }
        throw Refused(why + "\nThe running service is back at the version from before.");
    }
}

HeldWatch RunningApi::put(HeldWatch there, const Spec& spec, const std::string& recipe, bool paused, const Patience& patience, bool& outlets) {
    if (there.configuration.empty()) {
        // A registration that never started keeps its name for good, so another version needs another.
        const auto taken = std::any_of(configurations_.begin(), configurations_.end(), [&](const auto& one) {
            return one.str("id") == spec.watch_id && (one.str("mode") != "standing" || one.str("spec_sha256") != spec.digest);
        });
        there.configuration = taken ? spec.watch_id.substr(0, 80) + "-" + spec.digest.substr(0, 12) : spec.watch_id;
    }
    const auto reply = ask("POST", "/v1/configurations", object({{"id", there.configuration}, {"mode", "standing"}, {"recipe", recipe}}));
    outlets = reply.body.str("error") == "standing_revision_requires_backfill" && there.live() && spec.edition_sites() == EditionSites::all && yes(capabilities_, "publisher_refresh");
    if (outlets) return refresh(there, spec.digest, recipe);
    if (reply.status != 201) refused(reply.body);
    if (reply.body.str("spec_sha256") != spec.digest) throw Refused("The running service read another config under the name " + recipe + ", so it was started with another --specs folder.");
    return change(there, reply.body.str("revision"), spec.digest, paused, patience);
}

HeldWatch RunningApi::refresh(const HeldWatch& there, const std::string& digest, const std::string& recipe) {
    auto body = object({{"recipe", recipe}, {"expected_revision", there.revision}});
    if (yes(capabilities_, "publisher_extraction_refresh")) body.set("apply_extraction", true);
    const auto path = "/v1/collections/" + there.collection + "/publisher-refresh";
    const auto preview = ask("POST", path + "-preview", body);
    if (preview.status != 200) refused(preview.body);
    if (preview.body.str("spec_sha256") != digest)
        throw Refused("When the outlets of a live outlet watch change, the running service keeps its schedule, limits, pace and most settings of each\n"
                      "outlet, so this config would not run as it is written. Change the outlets first, and the rest in a second golive.");
    body.set("expected_spec_sha256", digest);
    body.set("idempotency_key", key());
    const auto reply = ask("POST", path, body);
    if (reply.status != 202) refused(reply.body);
    const auto now = shown(get("/v1/collections/" + there.collection));
    if (now.digest != digest) throw Refused("The running service does not show the watch as it was handed over.");
    return now;
}

void RunningApi::take_out(const HeldWatch& there) {
    act(there.collection, "stop");
    if (get("/v1/collections/" + there.collection).str("state") != "stopped") throw Refused("The running service still shows this watch.");
}

}  // namespace ghn
