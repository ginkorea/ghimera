// One standing-watch run (port of ghimera.watch.WatchRunner): seeds, link rules, catch-up and
// backfill, conditional requests, revisits, per-host pace, robots, blocks recorded and never
// bypassed, the terms gate before any request, and forums read as whole conversations.
// It emits taipan.external-item/2 objects and a ghimera.watch-run/1 receipt.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "fetch.hpp"
#include "json.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "spec.hpp"
#include "state.hpp"

namespace ghn {

class Worker;

struct RawBody {
    std::string sha256, content_type, body, source;
};

// robots.txt answers per origin, shared by every run in the process (an hour; an unreachable or
// throttled answer five minutes), with one read per origin at a time.
struct RobotsCache {
    struct Entry;
    std::mutex mu;
    std::map<std::string, std::shared_ptr<std::mutex>> locks;
    std::map<std::string, std::shared_ptr<Entry>> entries;
};

struct RunnerOptions {
    std::string egress;
    Worker* worker = nullptr;  // optional Python worker plugin (pdf_text, detect_language)
    int site_workers = 4;  // sites of one watch read concurrently (hosts stay one-at-a-time)
    std::shared_ptr<RobotsCache> robots;  // shared across runs; a private one when absent
    // Called after each site with that site's items and bytes, so a run never holds more than
    // a site's worth in memory (calls are serialized). Without it the run returns everything.
    std::function<void(std::vector<json::Value>&&, std::vector<RawBody>&&)> on_items;
};


struct RunResult {
    json::Value receipt;
    std::vector<json::Value> items;  // taipan.external-item/2, unvalidated (the sink validates)
    std::vector<RawBody> raw;        // original bytes, for a raw store
};

// Seed kinds the native core reads today. "index" and "records" refuse by name
// (seed_kind_not_native) and stay on the Python core until ported.
bool seed_kind_native(const std::string& kind);

// Item identity, byte-identical to the Python core.
std::string item_key(const Site& site, const std::string& url);
std::string item_identity(const Spec& spec, const std::string& key);
std::string content_digest(const std::string& title, const std::string& published_at, const std::string& body);
std::string next_page(const std::string& current, const std::vector<std::string>& links, const std::string& order);

class Runner {
public:
    Runner(Transport& transport, State& state, Pacer& pacer, const Decisions& decisions, RunnerOptions options = {});
    RunResult run(const Spec& spec, const std::string& run_id);

private:
    struct Run;
    using RobotsEntry = RobotsCache::Entry;
    struct Got;
    void site(Run& run, const Site& site);
    void flush(Run& run);
    static void tally(Run& run, const std::vector<json::Value>& items);
    std::vector<std::tuple<std::string, std::string, std::string>> candidates(Run& run, const Site& site);
    Got get(Run& run, const Site& site, const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers);
    bool paced(Run& run, const Site& site, const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers,
               Response& out, bool robots_txt, const Gate& gate);
    RobotsEntry robots_for(Run& run, const Site& site, const std::string& url, const Gate& gate);
    void emit_page(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known, bool revisit,
                   const std::string& url, const std::string& link_text, const Response& response, const Got& got);
    void emit_conversation(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known,
                           bool revisit, const std::string& url, const Response& response, const Got& got);

    Transport& transport_;
    State& state_;
    Pacer& pacer_;
    const Decisions& decisions_;
    RunnerOptions options_;
    std::shared_ptr<RobotsCache> robots_cache_;
};

}  // namespace ghn
