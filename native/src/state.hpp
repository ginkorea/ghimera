// The watch's private memory: the Python core's SQLite schema, unchanged (so the native core
// adopts a node's existing state and every item keeps its id and version), plus the tables the
// native core adds: conversations and their posts, daily caps, and the per-host robots record.
#pragma once

#include <condition_variable>
#include <deque>
#include <span>
#include "revisit.hpp"
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>


struct sqlite3;

namespace ghn {

enum class PendingCollections { none, standing, missions, all };

namespace publication { class Ledger; class Catalog; }
struct IndexWindow;
namespace json { class Value; }

struct CommitStats {
    long long waiting = 0, writes = 0, commits = 0, max_group = 0, longest_us = 0;
};

struct JournalUsage {
    static constexpr long long pressure_bytes = 8LL << 20;
    long long bytes = 0;
    bool held = false;
};

struct WorkloadCounts {
    long long queued = 0, running = 0, queued_watches = 0;
    long long delivery_entries = 0, delivery_items = 0, delivery_reservations = 0;
};

struct MissionCount {
    std::string state, hold;
    long long missions = 0, attempts = 0;
};

struct SeenItem {
    std::string item_id, url, etag, last_modified, content_sha256;
    int version = 0;
    double first_seen = 0, last_seen = 0;
    int revisits = 0;
    double last_changed = 0;
};

struct PageValidators {
    std::string etag, last_modified, body_sha256, response_url;
};

struct HostState {
    double cooldown_until = 0;
    std::string blocked_reason;
    int blocked_status = 0;
};

struct SeenPost {
    std::string item_id, content_sha256;
    int version = 0;
    int n = 0;
    std::string payload;  // the post as JSON, to rebuild whole snapshots after an incremental read
};

struct ConversationState {
    int post_count = 0;     // highest post number read
    int last_version = 0;   // conversation item version
    double first_seen = 0;
    bool closed = false;
};

struct IndexFile {
    long long id = 0;
    std::string url;
    double attempted_at = 0;
    bool named = false;
};

struct IndexLink {
    std::string url, pointer_url, file_url, file_sha256;
    double discovered_at = 0;
};

struct PendingDelivery {
    long long id = 0;
    std::string items, raw_sha, raw_type;
    int offset = 0, count = 0;
    double attempt_at = 0;
    std::string publication_pin;
};

struct ChannelVideoWork {
    double due;
    bool enriched;
};

class State {
public:
    // `directory` must be a real directory, owned by this user, mode 0700 (created when asked).
    static void prepare_directory(const std::string& directory, bool create, const std::string& purpose = "watch state");
    static int initial_page_bytes();
    explicit State(const std::string& directory, bool create = false, bool read_only = false);
    ~State();
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    JournalUsage journal();

    std::optional<SeenItem> item(const std::string& watch_id, const std::string& key);
    bool has_items(const std::string& watch_id);
    long long item_count(const std::string& watch_id);
    std::vector<std::pair<std::string, int>> item_versions(const std::string& watch_id, const std::string& after, int limit);
    std::set<std::string> known_keys(const std::string& watch_id, const std::vector<std::string>& keys);
    void save_item(const std::string& watch_id, const std::string& key, const std::string& item_id, const std::string& url,
                   const std::string& etag, const std::string& last_modified, const std::string& content_sha256,
                   int version, double now, bool changed, bool revisited);
    std::vector<std::string> due_revisits(const std::string& watch_id, const std::string& site_id,
                                          const std::vector<int>& ages, double now, int limit = 500,
                                          const std::function<bool(const std::string&, const std::string&)>& eligible = {},
                                          AdaptiveRevisit adaptive = {});
    void touch_item(const std::string& watch_id, const std::string& key, double now, bool revisited);
    // A closed conversation is never revisited again.
    void finish_revisits(const std::string& watch_id, const std::string& key, int ages);

    std::optional<PageValidators> page(const std::string& url);
    void save_page(const std::string& url, const std::string& etag, const std::string& last_modified,
                   const std::string& body_sha256, double now, const std::string& response_url = {});

    void record_request(const std::string& host, double now);
    int requests_since(const std::string& host, double since);
    HostState host(const std::string& host);
    void cool(const std::string& host, double until);
    void block(const std::string& host, const std::string& reason, int status, double now, double until);
    void unblock(const std::string& host, bool at_once = false);  // at_once: without the rest of the cooldown

    std::optional<std::string> cursor(const std::string& watch_id, const std::string& site_id);
    void set_cursor(const std::string& watch_id, const std::string& site_id, const std::string& next_url);
    bool index_first(const std::string& watch, const std::string& site);
    void set_index_first(const std::string& watch, const std::string& site, bool index_first);

    using PublisherLead = std::tuple<std::string, std::string, std::string>;  // URL, title, source date
    bool watch_frontier_full(const std::string& watch, const std::string& site);
    void queue_watch_leads(const std::string& watch, const std::string& site,
                           std::span<const PublisherLead> leads, double now);
    std::vector<PublisherLead> pending_watch_leads(const std::string& watch, const std::string& site, int limit);
    void attempt_watch_lead(const std::string& watch, const std::string& site, const std::string& url, double now);
    void finish_watch_lead(const std::string& watch, const std::string& site, const std::string& url);

    // The index frontier owns discovered files and article links until each is processed.
    void queue_index_files(const std::string& watch, const std::string& site, const std::string& pointer,
                           const std::vector<IndexWindow>& files);
    std::vector<IndexFile> pending_index_files(const std::string& watch, const std::string& site,
                                                 const std::string& pointer, int limit);
    void attempt_index_file(const std::string& watch, const std::string& site, const std::string& file, double now);
    bool finish_index_file(const std::string& watch, const std::string& site, const std::string& pointer,
                           const std::string& file, const std::string& sha256,
                           const std::vector<std::string>& links, double now,
                           const std::function<bool()>& cancelled = {});
    int pending_index_count(const std::string& watch, const std::string& site, int limit);
    bool index_backlog_full(const std::string& watch, const std::string& site, int item_limit);
    std::vector<IndexLink> pending_index_links(const std::string& watch, const std::string& site, int limit);
    void attempt_index_link(const std::string& watch, const std::string& site, const std::string& url, double now);
    void finish_index_link(const std::string& watch, const std::string& site, const std::string& url);

    // conversations (native)
    std::optional<ConversationState> conversation(const std::string& watch_id, const std::string& key);
    void save_conversation(const std::string& watch_id, const std::string& key, const ConversationState& c);
    std::optional<SeenPost> post(const std::string& conversation_id, const std::string& post_key);
    void save_post(const std::string& conversation_id, const std::string& post_key, const SeenPost& p, double now);
    std::vector<SeenPost> posts_of(const std::string& conversation_id);
    bool has_numbered_posts_through(const std::string& conversation_id, int last_post);

    std::optional<std::string> control_get(const std::string& kind, const std::string& key);
    void control_set(const std::string& kind, const std::string& key, const std::string& value);
    void control_erase(const std::string& kind, const std::string& key);
    void control_clear(const std::string& kind);
    struct PendingGrowth {
        std::string key, value;
        bool known, closed;
        int revisits, posts;
        double first_seen, last_seen;
    };
    std::vector<PendingGrowth> pending_growth(const std::string& watch_id, const std::string& after, int limit);
    std::vector<std::pair<std::string, std::string>> control_list(
        const std::string& kind, const std::string& after = "", int limit = 100);
    std::vector<std::string> control_due(double now, const std::string& after, PendingCollections pending);
    bool capture_revalidated(const std::string& collection, const std::string& site, const std::string& url);
    // Each visit receives a collection and the saved rows it references from one SQLite read snapshot.
    using SavedCollection = std::function<void(const std::string& id, const std::string& collection,
                                               const std::string& revision, const std::string& pending_revision,
                                               const std::string& active_run)>;
    void visit_saved_collections(const SavedCollection& visit);

    static constexpr int publisher_frontier_limit = 50'000;
    bool queue_publisher_leads(const std::string& watch, const std::string& site,
                               const std::vector<PublisherLead>& leads);
    std::vector<PublisherLead> publisher_leads(const std::string& watch, const std::string& site, int limit);
    void attempt_publisher_lead(const std::string& watch, const std::string& site, const std::string& url, double now);
    void finish_publisher_lead(const std::string& watch, const std::string& site, const std::string& url);
    struct PublisherCommentQueue {
        bool admitted;
        std::string replaced_page;
    };
    PublisherCommentQueue queue_publisher_comment_page(const std::string& scope, const std::string& article,
                                                       json::Value progress, double due,
                                                       const std::string& cursor_scope = {},
                                                       const std::string& cursor_prefix = {});
    struct PublisherCommentJob {
        std::string article, progress;
        long long retained_id;
    };
    std::vector<PublisherCommentJob> due_publisher_comment_pages(const std::string& scope, double now, int limit);
    long long retain_publisher_comment_page(const std::string& scope, const std::string& article,
                                       const std::string& progress, double due);
    void save_publisher_comment_page(const std::string& scope, const std::string& article,
                                     const std::string& progress, double due, long long retained_id = 0);
    void finish_publisher_comment_pages(const std::string& scope, const std::string& article, long long retained_id = 0);

    struct PublisherSitemap {
        std::string url, etag, last_modified, children;
        std::string validator_binding = {};
    };
    long long begin_publisher_sitemaps(const std::string& watch, const std::string& site,
                                      const std::vector<std::string>& roots);
    std::optional<PublisherSitemap> next_publisher_sitemap(const std::string& watch, const std::string& site, long long pass);
    std::vector<std::string> pending_publisher_sitemaps(const std::string& watch, const std::string& site);
    void reconcile_publisher_scope(const std::string& watch, const std::string& site,
                                   const std::vector<std::string>& roots,
                                   const std::function<bool(const std::string&)>& sitemap_allowed,
                                   const std::function<bool(const std::string&)>& article_allowed);
    void refresh_discovery(const std::string& watch, const std::string& site, bool publisher);
    void refresh_publisher_extraction(const std::string& watch, const std::string& site);
    void set_item_validators(const std::string& watch, const std::string& key,
                             const std::string& etag, const std::string& last_modified);
    bool queue_owner_post_leads(const std::string& scope, const std::vector<std::pair<std::string, std::string>>& leads);
    std::vector<std::pair<std::string, std::string>> owner_post_leads(const std::string& scope, int limit);
    bool fail_owner_post_lead(const std::string& scope, const std::string& key, int max_attempts);
    void finish_owner_post_lead(const std::string& scope, const std::string& key);
    void watch_post_owners(const std::string& scope, const std::vector<std::string>& owners, int maximum, bool seed = false);
    std::vector<std::string> due_post_owners(const std::string& scope, double now, int limit);
    void poll_post_owner(const std::string& scope, const std::string& owner, double due, bool active);
    void restore_owner_post_lead(const std::string& scope, const std::string& key, const std::string& payload, int attempts);
    void restore_post_owner(const std::string& scope, const std::string& owner, double due, int hits, bool seed, bool active);
    void queue_owner_post_thread(const std::string& scope, const std::string& article, double now, const std::string& payload);
    std::vector<std::pair<double, std::string>> due_owner_post_threads(const std::string& scope, double now, int limit);
    std::string owner_post_thread(const std::string& scope, const std::string& article);
    void save_owner_post_thread(const std::string& scope, const std::string& article, double due, const std::string& payload);
    void finish_owner_post_thread(const std::string& scope, const std::string& article);
    std::vector<std::pair<std::string, std::string>> owner_post_comment_candidates(const std::string& watch,
        const std::string& kind, double since, int limit);
    void retry_publisher_sitemap(const std::string& watch, const std::string& site, const std::string& url);
    void finish_publisher_sitemap(const std::string& watch, const std::string& site, long long pass,
                                  const PublisherSitemap& map, const std::vector<std::string>& children,
                                  const std::vector<PublisherLead>& articles);

    void queue_video_visit(const std::string& scope, const std::string& video, double due, const std::string& payload);
    std::vector<std::pair<double, std::string>> due_video_visits(const std::string& scope, double now, int limit);
    std::string video_visit(const std::string& scope, const std::string& video);
    struct VideoVisit {
        std::string video, payload;
        double due;
    };
    std::vector<VideoVisit> video_visits(const std::string& scope);
    void save_video_visit(const std::string& scope, const std::string& video, double due, const std::string& payload);

    ChannelVideoWork queue_channel_video(const std::string& scope, const std::string& video,
                                         const std::string& signature, double due);
    std::optional<ChannelVideoWork> channel_video(const std::string& scope, const std::string& video);
    void import_channel_video(const std::string& scope, const std::string& video, double due, bool enriched);
    bool has_video_work(const std::string& video_scope, const std::string& comment_scope);
    std::vector<std::string> due_channel_videos(const std::string& scope, double now, int limit);
    void finish_channel_video(const std::string& scope, const std::string& video, bool enriched);

    void transaction(const std::function<void()>& operation, bool commit = true);
    // Only for local updates safe to run on a peer thread. No callbacks to
    // external systems, thread-local state, or locks held by another submitter.
    void grouped_write(const std::function<void()>& operation);
    // Keep the primary operation on the caller's thread. Local, independently
    // reversible updates already waiting can share its commit.
    void write_with_pending(const std::function<void()>& operation);
    CommitStats commit_stats();
    void stage_delivery(const std::string& destination, const std::string& source,
                        const std::string& items, long long count, const std::string& raw_sha,
                        const std::string& raw_type, const std::string& raw_body, bool private_mission = false,
                        const std::string& publication_pin = {});
    std::vector<PendingDelivery> pending_deliveries(const std::string& destination, const std::string& source,
                                                    int max_items = 0);
    bool has_pending_delivery(const std::string& destination, const std::string& source);
    bool has_pending_standing_delivery(const std::string& source);
    std::string delivery_raw_body(const PendingDelivery& delivery);
    void partition_comment_rows(const std::string& from, const std::string& to, const std::string& source);
    long long pending_delivery_items(const std::string& destination, const std::string& source);
    WorkloadCounts workload_counts();
    std::vector<MissionCount> mission_counts();  // saved missions by state and by why they are held
    bool has_pending_watch(const std::string& source, const std::string& watch, const std::string& site = "",
                           const std::string& item_id = "");
    void prepare_delivery(long long id, int count, double now);
    void settle_delivery(const PendingDelivery& delivery, int total);

    // The Python watch's outbox, in its own tables: one waiting run per watch and its item lines.
    struct ArchiveDelivery {
        std::string run_id, spool_root, receipt;
        bool complete = false;
    };
    std::optional<ArchiveDelivery> archive_delivery(const std::string& watch);
    void start_archive_delivery(const std::string& watch, const std::string& run, const std::string& spool_root,
                                const std::string& receipt);
    void stage_archive_item(const std::string& watch, const std::string& run, const std::string& payload);
    void each_archive_item(const std::string& watch, const std::string& run,
                           const std::function<void(long long id, const std::string& payload)>& visit);
    void drop_archive_item(long long id);
    void complete_archive_delivery(const std::string& watch, const std::string& run, const std::string& receipt,
                                   bool complete = true);
    void settle_archive_delivery(const std::string& watch, const std::string& run);

    // daily caps per (source, collector), UTC day (native)
    int written_on(const std::string& source, const std::string& collector, const std::string& day);
    long long total_written(const std::string& source, const std::string& collector);
    void add_written(const std::string& source, const std::string& collector, const std::string& day, int n);

private:
    friend class publication::Ledger;
    friend class publication::Catalog;
    bool has_column(const std::string& table, const std::string& name);
    long long publisher_pending(const std::string& watch, const std::string& site);
    void queue_publisher_sitemaps(const std::string& watch, const std::string& site, long long pass,
                                  const std::vector<std::string>& urls);
    void exec(const char* sql);
    sqlite3* db_ = nullptr;
    std::recursive_mutex mu_;
    std::string wal_path_;
    bool pinned_ = false;
    double next_request_cleanup_ = 0;
    struct Write;
    void commit_ready(Write* leader, const std::function<void()>& primary);
    std::mutex writers_mu_;
    std::condition_variable writers_ready_;
    std::deque<Write*> writers_;
    CommitStats commits_;
};

}  // namespace ghn
