// One standing-watch run (port of ghimera.watch.WatchRunner): seeds, link rules, catch-up and
// backfill, conditional requests, revisits, per-host pace, robots, blocks recorded and never
// bypassed, the terms gate before any request, and forums read as whole conversations.
// It emits ghimera.external-item/2 objects and a ghimera.watch-run/1 receipt.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "fetch.hpp"
#include "json.hpp"
#include "media.hpp"
#include "pace.hpp"
#include "pages.hpp"
#include "policy.hpp"
#include "source_versions.hpp"
#include "spec.hpp"
#include "state.hpp"

namespace ghn::docs {
class Documents;
}

namespace ghn {

class AttendedBrowser;
class BrowserLog;
class MovementMemory;
struct MovementAlert;

class RunLog;
class SealedBrowser;
struct RecordsPolicy;
class Searcher;
class Worker;
class ForumAdapter;
struct Conversation;
struct EventRecord;
struct PublisherCommentPage;
struct Extracted;
struct CopyMatch;
struct NaverLead;
struct Listing;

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
    std::string page_namespace;
    std::string tor_proxy;     // socks5h://127.0.0.1:PORT, for sites with route = "tor"
    Worker* worker = nullptr;  // optional Python capabilities
    SealedBrowser* browser = nullptr;     // --browser: scripts run here; without it a worker's browser does
    AttendedBrowser* attended = nullptr;  // --attended-browser: a person's browser; without it a worker's
    docs::Documents* documents = nullptr;  // --documents: PDF and Word files read without Python
    const Searcher* search = nullptr;  // --search; without it a search goes to the worker
    BrowserLog* browser_log = nullptr;  // told what the browsers do in a run without --records
    const RecordsPolicy* records = nullptr;  // --records: a log of each run, and its pages as they came
    bool telegram_worker = false;
    bool ais_worker = false;
    bool telegram_public_audio = false;
    std::string telegram_audio_bucket;
    ObjectStore* media_store = nullptr;
    const MediaAdmissions* media_admissions = nullptr;
    std::string media_spool_directory;
    bool retain_origin_evidence = false;  // destination is configured to retain original evidence
    bool response_only = false;
    int watch_request_max_items = 0;
    bool allow_robots_override = true;
    bool resumable_run = false;
    bool afresh = false;  // a page counts as never read, whatever an earlier run made of it
    SourceVersions* versions = nullptr;       // --source-versions: every version of chosen addresses is kept
    std::shared_ptr<const PageReader> pages;  // --sealed-pages; without it pages are parsed in this process
    std::optional<LanguageRules> detect_language;  // for sites that name no language and no rules of their own
    int site_workers = 4;  // sites of one watch read concurrently (hosts stay one-at-a-time)
    std::shared_ptr<RobotsCache> robots;  // shared across runs; a private one when absent
    MovementMemory* movement = nullptr;
    // Called after each site with that site's items and bytes, so a run never holds more than
    // a site's worth in memory (calls are serialized). Without it the run returns everything.
    std::function<void(std::vector<json::Value>&&, std::vector<RawBody>&&)> on_items;
    // Called in the same local transaction that advances the item's version.
    std::function<void(const json::Value&, const json::Array&, const RawBody&)> stage_items;
    std::function<bool()> cancelled;
    std::function<bool()> interrupt_fetch;
    std::function<double()> request_time;
    std::function<int()> youtube_comment_room;
    std::function<int(const Site&)> jetstream_room;
    std::function<int()> telegram_room;
    std::function<int()> article_delivery_room;
};


struct RunResult {
    json::Value receipt;
    std::vector<json::Value> items;  // ghimera.external-item/2, unvalidated (the sink validates)
    std::vector<RawBody> raw;        // original bytes, for a raw store
};

struct CaptureResult {
    json::Value receipt;
    std::optional<Response> response;
};

struct CaptureOptions {
    bool response_only = false;
    std::vector<std::pair<std::string, std::string>> validators;
};

// Seed kinds implemented by the native core.
bool seed_kind_native(const std::string& kind);

// Item identity, byte-identical to the Python core.
std::string item_key(const Site& site, const std::string& url);
std::string item_identity(const Spec& spec, const std::string& key);
std::string content_digest(const std::string& title, const std::string& published_at, const std::string& body);
std::string next_page(const std::string& current, const std::vector<std::string>& links, const std::string& order,
                      const std::string& query_parameter = "");

class Runner {
public:
    Runner(Transport& transport, State& state, Pacer& pacer, const Decisions& decisions, RunnerOptions options = {});
    RunResult run(const Spec& spec, const std::string& run_id);
    // The spec's one page from an answer that is here already. Nothing is contacted.
    RunResult read(const Spec& spec, const std::string& run_id, const Response& response);
    CaptureResult capture(const Spec& spec, const std::string& run_id,
                          const std::vector<std::pair<std::string, std::string>>& validators);

private:
    struct Run;
    struct GroundedPage;
    struct RenderedPage;
    using RobotsEntry = RobotsCache::Entry;
    struct Got;
    struct YoutubeVideoBatch;
    static std::pair<std::string, std::string> robots_record(const Site& site, const Got& got);
    void site(Run& run, const Site& site);
    void discover_publisher_site(Run& run, const Site& site);
    bool reserve_publisher_request(Run& run, const Site& site, bool discovery);
    bool reserve_request_item(const std::string& run_id, const std::string& key);
    json::Value ground_site(Run& run, const Site& site, const std::string& trigger);
    void flush(Run& run);
    static void tally(Run& run, const std::vector<json::Value>& items);
    std::vector<std::tuple<std::string, std::string, std::string>> candidates(
        Run& run, const Site& site, std::vector<std::function<void()>>& checkpoints, bool& complete, int page_limit,
        bool durable_discovery = false, std::optional<bool> index_first = std::nullopt,
        const ForumAdapter* forum = nullptr);
    // runner_search.inc: searches, and pages on hosts that are not a site's own.
    struct Asked;
    bool searchable() const;
    Asked ask_search(Run& run, const std::string& query, const std::string& language, int results, const std::string& progress = "");
    json::Value found_by(const Run& run, const Site& site, const std::string& key);
    std::optional<bool> hold_elsewhere(Run& run, const Site& home, const std::string& url, json::Value note);
    void move_elsewhere(Run& run, const Site& site, const std::string& url, const std::string& target);
    bool try_elsewhere(const Run& run, const std::string& key);
    void read_elsewhere(Run& run, const Site& home);
    bool queue_reference(Run& run, const Site& home, const std::string& parent, const std::string& url, json::Value note);
    void want_citing(Run& run, const Site& site, const std::string& key, const std::string& url, const std::string& title);
    void ask_citing(Run& run, const Site& home);
    // Search answers for a search seed, as (url, title, ""), at most once per every_seconds.
    std::vector<std::tuple<std::string, std::string, std::string>> search_leads(Run& run, const Site& site, const Seed& seed);
    bool keep_first_new(Run& run, const Site& site, std::vector<State::PublisherLead>& found,
                        std::map<std::string, size_t>& places, size_t from, const ForumAdapter* forum);
    void note_api_relations(Run& run, const Site& site, const std::string& page, const Listing& listing);
    void emit_listing(Run& run, const Site& site, const Seed& seed, const std::string& url, const Got& got, const Listing& listing);
    // Reads a thread's further pages into `conversation`; see runner.cpp.
    struct ThreadPages;
    Response attended_page(Run& run, Worker& worker, const std::string& url, double timeout,
                           const std::function<bool()>& cancelled);
    Response own_browser_page(Run& run, const Site& site, const std::string& url);
    ThreadPages read_thread_pages(Run& run, const Site& site, const ForumAdapter& forum, const std::string& key,
                                  const std::set<std::string>& stored, const std::string& url, const std::string& body,
                                  const std::string& page, Conversation& conversation);
    std::string page_html(Run& run, const Site& site, const Response& response, std::string* charset, json::Value* render);
    void note_selectors(Run& run, const Site& site, const std::string& url, const Extracted& read);
    void name_copy(Run& run, const CopyMatch& copy, const std::string& url);
    void queue_linked(Run& run, const Site& site, const std::string& key, const std::string& url,
                      const std::vector<std::string>& links);
    int discover_publisher_sitemaps(Run& run, const Site& site, const std::vector<std::string>& roots, int page_limit);
    Got get(Run& run, const Site& site, const std::string& url,
            const std::vector<std::pair<std::string, std::string>>& headers, bool cited = false,
            std::FILE* output = nullptr, long long media_cap = 0, ResponseBodySink* body_sink = nullptr,
            const std::function<bool(const std::string&)>& redirect_scope = {}, bool index_archive = false, bool item = false);
    Got get_through(Run& run, const Site& site, const std::string& url,
                    const std::vector<std::pair<std::string, std::string>>& headers, bool cited,
                    std::FILE* output, long long media_cap, ResponseBodySink* body_sink,
                    const std::function<bool(const std::string&)>& redirect_scope, bool index_archive, bool item);
    bool validators_hold(const Run& run, const Site& site, const std::string& url,
                         const std::vector<std::pair<std::string, std::string>>& headers);
    void note_validators(const Run& run, const Site& site, const std::string& url, const Response& response);
    Got get_origin(Run& run, const Site& site, const std::string& url,
                   const std::vector<std::pair<std::string, std::string>>& headers, bool cited,
                   std::FILE* output, long long media_cap, ResponseBodySink* body_sink,
                   const std::function<double()>& resource_time = {}, bool item = false);
    bool paced(Run& run, const Site& site, const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers,
               Response& out, bool robots_txt, const Gate& gate, bool cited = false,
               const RobotsRules* redirect_rules = nullptr, std::FILE* output = nullptr, long long media_cap = 0,
               const Seed* api_seed = nullptr, ResponseBodySink* body_sink = nullptr,
               const std::function<double()>& resource_time = {});
    // `language` is the page's, for reading its pictures; what was read goes into `readings`.
    json::Value capture_refs(Run& run, const Site& site, const std::string& item, const std::string& digest,
                             const std::string& published_at, const std::vector<MediaPosition>& positions,
                             const std::string& language = {}, json::Value* readings = nullptr);
    // Decodes a picture and reads its words; an outcome when it is not to be stored.
    std::string read_picture(Run& run, const Site& site, const std::string& url, const std::string& body, const std::string& language, json::Value& found);
    RobotsEntry robots_for(Run& run, const Site& site, const std::string& url, const Gate& gate, bool cited,
                           const std::function<double()>& resource_time = {});
    RenderedPage render_page(Run& run, const Site& site, const Response& response);
    std::string tell_language(Run& run, const Site& site, const std::string& text, Extracted& ex);
    bool emit_extracted(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known,
                        bool revisit, const std::string& url, const std::string& link_text, const Got& got,
                        Extracted extracted, const RawBody& raw, const std::string& charset,
                        const EventRecord* event = nullptr, const IndexLink* index = nullptr,
                        const GroundedPage* grounding = nullptr, const std::function<void()>& commit = {},
                        bool publisher_link_refresh = false, const std::function<bool()>& reserve_delivery = {});
    void emit_records(Run& run, const Site& site, const Seed& seed);
    void emit_ranked_chart(Run& run, const Site& site, const Seed& seed);
    void read_discord_pages(Run& run, const Site& site);
    std::optional<std::string> emit_discord_messages(Run& run, const Site& site, const std::string& key,
                                                     const std::optional<SeenItem>& known, bool revisit,
                                                     const std::string& url, const Got& got, int& emitted);
    void emit_naver(Run& run, const Site& site);
    void emit_first_alert(Run& run, const Site& site);
    void emit_pageviews(Run& run, const Site& site);
    void emit_wikimedia_edits(Run& run, const Site& site);
    void emit_aircraft(Run& run, const Site& site);
    void emit_maritime(Run& run, const Site& site);
    bool publish_movement(Run& run, const Site& site, const Got& got, const RawBody& digest,
                          double observed, const std::vector<MovementAlert>& alerts);
    void emit_naver_comments(Run& run, const Site& site);
    void schedule_naver_comments(const Run& run, const Site& site, const std::string& article,
                                 const NaverLead& lead, const json::Value& community);
    void emit_api(Run& run, const Site& site, const Seed& seed, int& emitted, int& pages);
    void emit_jetstream(Run& run, const Site& site, const Seed& seed);
    void emit_telegram(Run& run, const Site& site, const Seed& seed);
    void emit_youtube_atom(Run& run, const Site& site, const Seed& seed, int& emitted, int& video_batches);
    void emit_youtube_backlog(Run& run, const Site& site, const YoutubeAtomRecipe& recipe, int& emitted, int& video_batches);
    void schedule_youtube_comments(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                                   const EventRecord& item, bool known);
    bool fetch_youtube_api(Run& run, const Site& site, const YoutubeAtomRecipe::VideoRecipe& plan,
                           const std::string& endpoint, const std::string& query, Got& got, json::Array& rows);
    std::optional<json::Value> youtube_channel_info(Run& run, const Site& site, const YoutubeAtomRecipe& recipe);
    bool fetch_youtube_videos(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                              const std::vector<std::string>& ids, int& batches, YoutubeVideoBatch& batch);
    bool emit_youtube_video(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                            const YoutubeVideoBatch& batch, EventRecord& item, const std::optional<SeenItem>& known);
    void emit_youtube_comments(Run& run);
    bool visit_youtube_comments(Run& run, const Site& site, const YoutubeAtomRecipe& recipe,
                                const std::string& scope, const std::string& video, int& emitted, int limit);
    void discover_index(Run& run, const Site& site, const Seed& seed);
    void read_indexes(Run& run, const Site& site, const ForumAdapter* forum);
    void emit_page(Run& run, const Site& site, const std::string& key, const std::optional<SeenItem>& known, bool revisit,
                   const std::string& url, const std::string& link_text, const Response& response, const Got& got,
                   const IndexLink* index = nullptr, const GroundedPage* grounding = nullptr,
                   const std::string& date_hint = {}, bool publisher_link_refresh = false, int* publisher_comments_room = nullptr);
    bool emit_publisher_comments(Run& run, const Site& site, const Got& got, const RawBody& raw,
                                 const std::string& charset, const EventRecord& article, const std::string& root,
                                 const std::string& cursor_key, PublisherCommentPage& page, int& room,
                                 long long retained_id = 0);
    void read_publisher_comment_pages(Run& run, const Site& site, int& item_room, int& page_room,
                                      int& requested, int attempts);
    void emit_conversation(Run& run, const Site& site, const ForumAdapter& forum, const std::string& key,
                           const std::optional<SeenItem>& known, bool revisit, const std::string& url,
                           const Response& response, const Got& got, const IndexLink* index, int withheld_through = 0);
    struct ForumGrowth {
        std::string key, url;
        int listed = 0;
        double last_read = 0;
    };
    void note_forum_growth(const Spec& spec, const ForumAdapter& forum, const std::string& key,
                           const State::PublisherLead& lead);
    std::vector<ForumGrowth> due_forum_growth(Run& run, const Site& site);
    void finish_forum_growth(const Spec& spec, const ForumGrowth& growth);

    Transport& transport_;
    State& state_;
    Pacer& pacer_;
    const Decisions& decisions_;
    RunnerOptions options_;
    std::shared_ptr<RobotsCache> robots_cache_;
    std::shared_ptr<const PageReader> pages_;
};

}  // namespace ghn
