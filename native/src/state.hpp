// The watch's private memory: the Python core's SQLite schema, unchanged (so the native core
// adopts a node's existing state and every item keeps its id and version), plus the tables the
// native core adds: conversations and their posts, daily caps, and the per-host robots record.
#pragma once
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct sqlite3;

namespace ghn {

struct SeenItem {
    std::string item_id, url, etag, last_modified, content_sha256;
    int version = 0;
    double first_seen = 0, last_seen = 0;
    int revisits = 0;
};

struct PageValidators {
    std::string etag, last_modified, body_sha256;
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

class State {
public:
    // `directory` must be a real directory, owned by this user, mode 0700 (created when asked).
    explicit State(const std::string& directory, bool create = false);
    ~State();
    State(const State&) = delete;
    State& operator=(const State&) = delete;

    std::optional<SeenItem> item(const std::string& watch_id, const std::string& key);
    std::set<std::string> known_keys(const std::string& watch_id, const std::vector<std::string>& keys);
    void save_item(const std::string& watch_id, const std::string& key, const std::string& item_id, const std::string& url,
                   const std::string& etag, const std::string& last_modified, const std::string& content_sha256,
                   int version, double now, bool changed, bool revisited);
    std::vector<std::string> due_revisits(const std::string& watch_id, const std::string& site_id,
                                          const std::vector<int>& ages, double now, int limit = 500);
    void touch_item(const std::string& watch_id, const std::string& key, double now, bool revisited);
    // A closed conversation is never revisited again.
    void finish_revisits(const std::string& watch_id, const std::string& key, int ages);

    std::optional<PageValidators> page(const std::string& url);
    void save_page(const std::string& url, const std::string& etag, const std::string& last_modified,
                   const std::string& body_sha256, double now);

    void record_request(const std::string& host, double now);
    int requests_since(const std::string& host, double since);
    HostState host(const std::string& host);
    void cool(const std::string& host, double until);
    void block(const std::string& host, const std::string& reason, int status, double now, double until);
    void unblock(const std::string& host);

    std::optional<std::string> cursor(const std::string& watch_id, const std::string& site_id);
    void set_cursor(const std::string& watch_id, const std::string& site_id, const std::string& next_url);

    // conversations (native)
    std::optional<ConversationState> conversation(const std::string& watch_id, const std::string& key);
    void save_conversation(const std::string& watch_id, const std::string& key, const ConversationState& c);
    std::optional<SeenPost> post(const std::string& conversation_id, const std::string& post_key);
    void save_post(const std::string& conversation_id, const std::string& post_key, const SeenPost& p, double now);
    std::vector<SeenPost> posts_of(const std::string& conversation_id);

    // daily caps per (source, collector), UTC day (native)
    int written_on(const std::string& source, const std::string& collector, const std::string& day);
    void add_written(const std::string& source, const std::string& collector, const std::string& day, int n);

private:
    void exec(const char* sql);
    sqlite3* db_ = nullptr;
    std::recursive_mutex mu_;
};

}  // namespace ghn
