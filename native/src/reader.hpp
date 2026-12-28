// What reads a site. A SiteReader turns one kind of seed into items; the run (pace, robots, terms,
// budgets, saving and delivery) belongs to the Runner, and a reader reaches it only through a Visit.
//
// A new reader is a class here or in its own file, and one line in the table in reader.cpp. The
// runner never asks which reader it has. Most sites need no class: a config picks a general reader
// and says what it should look for (docs/READERS.md).
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "html.hpp"
#include "records.hpp"
#include "runner.hpp"

namespace ghn {

using Headers = std::vector<std::pair<std::string, std::string>>;

// One answered request, with the decision it was made under.
struct Got {
    bool ok = false;
    Response response;
    std::shared_ptr<RobotsCache::Entry> robots;
    Gate gate;
    bool overridden = false;  // a robots rule was passed under the recorded decision
    bool declared_ua = false;
};

struct ApiCredential {
    std::string secret;
    Headers headers;
};

// One site in one run, as its reader sees it.
class Visit {
public:
    using RunState = Runner::Run;
    Visit(Runner& runner, RunState& run, const Site& site);

    const Spec& spec;
    const Site& site;
    State& state;

    double now() const;
    bool stopped() const;
    void refuse(const std::string& url, const std::string& reason, const std::string& detail = "");
    void count(const std::string& what, int n = 1);
    bool read_site();
    void read_seeds();
    void ranked(const Seed&);
    void messages(const Seed&);
    void alerts(const Seed&);
    void owner_post(const Seed&);
    void stream(const Seed&);
    void channel(const Seed&);
    void video_channel(const Seed&);
    void candidate();
    void list_page();
    void unchanged();

    // A page, at the site's pace and under its robots rules and terms.
    Got get(const std::string& url, const Headers& headers = {});
    // One request to an API seed: no redirects, its quota kept. False when it was not answered.
    bool ask(const Seed& seed, const std::string& url, const Headers& headers, Got& got);
    Got fixed(const std::string& url, const Headers& headers, long long maximum);
    Gate gate(const std::string& url) const;
    bool replaying() const;
    bool private_mission() const;
    artifacts::InputCache* artifact_inputs() const;

    // Keeps an item. False when it is the version already held. `commit` runs in the same transaction.
    bool keep(const std::string& key, const std::optional<SeenItem>& known, const std::string& url, const Got& got,
              Extracted content, const RawBody& raw, const EventRecord& event, const std::function<void()>& commit = {});
    // Hands on what is held after every 2,000 items, so that a busy site stays within memory.
    void flush_after(int kept);
    // A single-site row group shares one original, delivery and rollback scope.
    void stage_rows(const RawBody& origin, const std::function<void()>& write);
    void keep_raw(RawBody raw);  // when items are not staged one by one

private:
    Runner& runner_;
    RunState& run_;
};

class SiteReader {
public:
    virtual ~SiteReader() = default;
    // Called once for each of the site's seeds of this kind, in order, on one object per run.
    virtual void read(Visit& visit, const Seed& seed) = 0;
};

std::optional<ApiCredential> api_credential(const ApiRecipe& api);
std::string http_validator_binding(const std::string& url, const std::string& etag, const std::string& modified,
                                   const std::string& observation);
bool direct_response(const Response& response, const std::string& requested_url);
json::Value event_fields(const EventRecord& event);
std::string observed_content_digest(const std::string& title, const std::string& published, const std::string& body,
                                    const json::Value& links, const json::Value& event);

}  // namespace ghn
