#include "state.hpp"
#include "revisit.hpp"
#include "outbox_codec.hpp"
#include "compat/records.hpp"

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <memory>
#include <set>
#include <stdexcept>

#include "index.hpp"
#include "private_store.hpp"
#include "util.hpp"

namespace ghn {

namespace {

// Use the same expressions in the indexes and in the scheduler query so SQLite can seek.
#define GHN_CONTROL_PENDING "kind='collections' AND json_type(value,'$.active_run')='text'"
#define GHN_CONTROL_TIMED "kind='collections' AND json_extract(value,'$.state') IN ('active','awaiting_round')"
#define GHN_CONTROL_DUE "CASE json_extract(value,'$.state') WHEN 'active' THEN json_extract(value,'$.next_run_at')" \
                        " WHEN 'awaiting_round' THEN json_extract(value,'$.deadline') END"
#define GHN_CONTROL_QUEUED_CAPTURE "kind>='runs:' AND kind<'runs;' AND json_extract(value,'$.state')='queued'" \
                                   " AND json_type(value,'$.capture')='object'"
#define GHN_CONTROL_CAPTURE_DEADLINE "(json_extract(value,'$.queued_at')+json_extract(value,'$.capture.max_seconds'))"
#define GHN_CONTROL_CAPTURE_SITE "json_extract(value,'$.leads[0].site_id')"
#define GHN_CONTROL_CAPTURE_URL "json_extract(value,'$.leads[0].url')"
#define GHN_CONTROL_REVALIDATED "kind>='runs:' AND kind<'runs;' AND json_extract(value,'$.state')='completed'" \
    " AND (json_type(value,'$.capture.if_none_match')='text' OR json_type(value,'$.capture.if_modified_since')='text')" \
    " AND json_extract(value,'$.receipt.original_response.status') IN (200,304)" \
    " AND json_extract(value,'$.receipt.original_response.needs_incumbent_http')=0"

constexpr auto control_table = "CREATE TABLE IF NOT EXISTS native_control ("
                               "kind TEXT NOT NULL, id TEXT NOT NULL, value TEXT NOT NULL, PRIMARY KEY(kind,id))";

const char* kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS items (
    watch_id TEXT NOT NULL, item_key TEXT NOT NULL, item_id TEXT NOT NULL, url TEXT NOT NULL,
    etag TEXT NOT NULL DEFAULT '', last_modified TEXT NOT NULL DEFAULT '',
    content_sha256 TEXT NOT NULL, version INTEGER NOT NULL,
    first_seen REAL NOT NULL, last_seen REAL NOT NULL, last_changed REAL NOT NULL,
    revisits INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (watch_id, item_key));
CREATE INDEX IF NOT EXISTS native_naver_article_recency ON items(watch_id,first_seen,item_key)
    WHERE item_key >= 'naver:' AND item_key < 'naver;';
CREATE TABLE IF NOT EXISTS pages (
    url TEXT PRIMARY KEY, etag TEXT NOT NULL DEFAULT '', last_modified TEXT NOT NULL DEFAULT '',
    body_sha256 TEXT NOT NULL DEFAULT '', checked_at REAL NOT NULL, response_url TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS requests (host TEXT NOT NULL, at REAL NOT NULL);
CREATE INDEX IF NOT EXISTS requests_host_at ON requests (host, at);
CREATE TABLE IF NOT EXISTS hosts (
    host TEXT PRIMARY KEY, cooldown_until REAL NOT NULL DEFAULT 0,
    blocked_reason TEXT NOT NULL DEFAULT '', blocked_status INTEGER NOT NULL DEFAULT 0,
    blocked_at REAL NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS cursors (
    watch_id TEXT NOT NULL, site_id TEXT NOT NULL, next_url TEXT NOT NULL,
    PRIMARY KEY (watch_id, site_id));
CREATE TABLE IF NOT EXISTS native_index_files (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL,
    pointer_url TEXT NOT NULL, url TEXT NOT NULL, named INTEGER NOT NULL, attempted_at REAL NOT NULL DEFAULT 0,
    done INTEGER NOT NULL DEFAULT 0, UNIQUE(watch_id, site_id, url));
CREATE INDEX IF NOT EXISTS native_index_files_pending
    ON native_index_files (watch_id, site_id, pointer_url, attempted_at, named DESC, id) WHERE done=0;
CREATE TABLE IF NOT EXISTS native_index_links (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL, url TEXT NOT NULL,
    pointer_url TEXT NOT NULL, file_url TEXT NOT NULL, file_sha256 TEXT NOT NULL,
    discovered_at REAL NOT NULL, attempted_at REAL NOT NULL DEFAULT 0,
    UNIQUE(watch_id, site_id, url));
CREATE INDEX IF NOT EXISTS native_index_links_pending
    ON native_index_links (watch_id, site_id, attempted_at, id);
CREATE INDEX IF NOT EXISTS native_index_links_order
    ON native_index_links (watch_id, site_id, max(discovered_at,attempted_at), attempted_at != 0, id);
CREATE TABLE IF NOT EXISTS native_index_turns (
    watch_id TEXT NOT NULL, site_id TEXT NOT NULL, index_first INTEGER NOT NULL CHECK(index_first IN (0,1)),
    PRIMARY KEY(watch_id, site_id));
CREATE TABLE IF NOT EXISTS native_watch_leads (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL, url TEXT NOT NULL,
    title TEXT NOT NULL, published TEXT NOT NULL, discovered_at REAL NOT NULL,
    attempted_at REAL NOT NULL DEFAULT 0, UNIQUE(watch_id,site_id,url));
CREATE INDEX IF NOT EXISTS native_watch_leads_order
    ON native_watch_leads (watch_id, site_id, max(discovered_at,attempted_at), attempted_at != 0, id);
CREATE TABLE IF NOT EXISTS native_conversations (
    watch_id TEXT NOT NULL, item_key TEXT NOT NULL, post_count INTEGER NOT NULL,
    last_version INTEGER NOT NULL, first_seen REAL NOT NULL, closed INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (watch_id, item_key));
CREATE TABLE IF NOT EXISTS native_posts (
    conversation_id TEXT NOT NULL, post_key TEXT NOT NULL, item_id TEXT NOT NULL,
    content_sha256 TEXT NOT NULL, version INTEGER NOT NULL, first_seen REAL NOT NULL,
    n INTEGER NOT NULL DEFAULT 0, payload TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (conversation_id, post_key));
)SQL"
"CREATE INDEX IF NOT EXISTS native_control_pending ON native_control(id) WHERE " GHN_CONTROL_PENDING ";"
"CREATE INDEX IF NOT EXISTS native_control_timed ON native_control((" GHN_CONTROL_DUE "),id) WHERE " GHN_CONTROL_TIMED ";"
"CREATE INDEX IF NOT EXISTS native_control_capture_deadlines ON native_control(" GHN_CONTROL_CAPTURE_DEADLINE ",kind)"
    " WHERE " GHN_CONTROL_QUEUED_CAPTURE ";"
"CREATE INDEX IF NOT EXISTS native_control_revalidated ON native_control(kind," GHN_CONTROL_CAPTURE_SITE ","
    GHN_CONTROL_CAPTURE_URL ") WHERE " GHN_CONTROL_REVALIDATED ";"
R"SQL(
CREATE TABLE IF NOT EXISTS native_publisher_leads (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL, url TEXT NOT NULL,
    title TEXT NOT NULL, published TEXT NOT NULL, attempted_at REAL NOT NULL DEFAULT 0,
    UNIQUE(watch_id,site_id,url));
CREATE INDEX IF NOT EXISTS native_publisher_pending ON native_publisher_leads(watch_id,site_id,attempted_at,id);
CREATE TABLE IF NOT EXISTS native_publisher_comment_pages (
    scope TEXT NOT NULL, article TEXT NOT NULL, due REAL NOT NULL, progress TEXT NOT NULL,
    PRIMARY KEY(scope,article));
CREATE INDEX IF NOT EXISTS native_publisher_comment_pages_due ON native_publisher_comment_pages(scope,due,article);
CREATE TABLE IF NOT EXISTS native_publisher_comment_retained (
    id INTEGER PRIMARY KEY, scope TEXT NOT NULL, article TEXT NOT NULL, due REAL NOT NULL, progress TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS native_publisher_comment_retained_due ON native_publisher_comment_retained(scope,due,id);
CREATE TABLE IF NOT EXISTS native_publisher_sitemaps (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, site_id TEXT NOT NULL, url TEXT NOT NULL,
    pass INTEGER NOT NULL, pending INTEGER NOT NULL DEFAULT 1, retry INTEGER NOT NULL DEFAULT 0,
    etag TEXT NOT NULL DEFAULT '', last_modified TEXT NOT NULL DEFAULT '', children TEXT NOT NULL DEFAULT '',
    validator_binding TEXT NOT NULL DEFAULT '',
    UNIQUE(watch_id,site_id,url));
CREATE INDEX IF NOT EXISTS native_publisher_sweep ON native_publisher_sitemaps(watch_id,site_id,pass,id);
CREATE INDEX IF NOT EXISTS native_publisher_maps_pending
    ON native_publisher_sitemaps(watch_id,site_id,pass,id) WHERE pending=1;
CREATE TABLE IF NOT EXISTS native_naver_leads (
    id INTEGER PRIMARY KEY, scope TEXT NOT NULL, key TEXT NOT NULL, payload TEXT NOT NULL,
    attempts INTEGER NOT NULL DEFAULT 0, UNIQUE(scope,key));
CREATE INDEX IF NOT EXISTS native_naver_leads_pending ON native_naver_leads(scope,attempts,id);
CREATE TABLE IF NOT EXISTS native_naver_blogs (
    scope TEXT NOT NULL, owner TEXT NOT NULL, due REAL NOT NULL DEFAULT 0,
    hits INTEGER NOT NULL DEFAULT 1, seed INTEGER NOT NULL, active INTEGER NOT NULL DEFAULT 1,
    PRIMARY KEY(scope,owner));
CREATE INDEX IF NOT EXISTS native_naver_blogs_due ON native_naver_blogs(scope,due) WHERE active=1;
CREATE TABLE IF NOT EXISTS native_naver_threads (
    scope TEXT NOT NULL, article TEXT NOT NULL, due REAL NOT NULL, payload TEXT NOT NULL,
    PRIMARY KEY(scope,article));
CREATE INDEX IF NOT EXISTS native_naver_threads_due ON native_naver_threads(scope,due,article) WHERE due>=0;
CREATE TABLE IF NOT EXISTS native_youtube_visits (
    scope TEXT NOT NULL, video TEXT NOT NULL, due REAL NOT NULL, payload TEXT NOT NULL,
    PRIMARY KEY(scope,video));
CREATE INDEX IF NOT EXISTS native_youtube_visits_due ON native_youtube_visits(scope,due,video) WHERE due >= 0;
CREATE TABLE IF NOT EXISTS native_youtube_videos (
    scope TEXT NOT NULL, video TEXT NOT NULL, signature TEXT NOT NULL, due REAL NOT NULL,
    enriched INTEGER NOT NULL DEFAULT 0, PRIMARY KEY(scope,video));
CREATE INDEX IF NOT EXISTS native_youtube_videos_due ON native_youtube_videos(scope,due,video) WHERE due >= 0;
CREATE TABLE IF NOT EXISTS archive_delivery_runs (
    watch_id TEXT PRIMARY KEY, run_id TEXT NOT NULL, spool_root TEXT NOT NULL,
    receipt TEXT NOT NULL, complete INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS archive_delivery_items (
    id INTEGER PRIMARY KEY, watch_id TEXT NOT NULL, run_id TEXT NOT NULL, payload TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS archive_delivery_items_run ON archive_delivery_items(watch_id,run_id,id);
CREATE TABLE IF NOT EXISTS native_outbox (
    id INTEGER PRIMARY KEY, destination TEXT NOT NULL, source TEXT NOT NULL, items TEXT NOT NULL,
    raw_sha TEXT NOT NULL, raw_type TEXT NOT NULL, raw_body BLOB NOT NULL,
    item_offset INTEGER NOT NULL DEFAULT 0, attempt_count INTEGER NOT NULL DEFAULT 0,
    attempt_at REAL NOT NULL DEFAULT 0, item_total INTEGER,
    private_mission INTEGER NOT NULL DEFAULT 0 CHECK(private_mission IN (0, 1)),
    publication_pin TEXT NOT NULL DEFAULT '');
CREATE INDEX IF NOT EXISTS native_outbox_queue ON native_outbox (destination, source, id);
CREATE INDEX IF NOT EXISTS native_outbox_raw_sha ON native_outbox (raw_sha) WHERE raw_sha <> '';
CREATE TABLE IF NOT EXISTS native_outbox_raw (
    sha TEXT PRIMARY KEY, body BLOB NOT NULL);
CREATE TABLE IF NOT EXISTS native_daily (
    source TEXT NOT NULL, collector TEXT NOT NULL, day TEXT NOT NULL, written INTEGER NOT NULL,
    PRIMARY KEY (source, collector, day));
)SQL";

void check_pressure(int code) {
    switch (code & 0xff) {
        case SQLITE_FULL: throw DatabaseError("collector storage full");
        case SQLITE_LOCKED:
        case SQLITE_BUSY: throw DatabaseError("collector storage busy");
        case SQLITE_IOERR: throw DatabaseError("collector storage unavailable");
    }
}

class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) {
        if (const auto code = sqlite3_prepare_v2(db, sql, -1, &s_, nullptr); code != SQLITE_OK) {
            check_pressure(code);
            throw std::runtime_error(std::string("state: ") + sqlite3_errmsg(db));
        }
    }
    ~Stmt() { sqlite3_finalize(s_); }
    Stmt& text(int i, const std::string& v) { sqlite3_bind_text(s_, i, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT); return *this; }
    Stmt& blob(int i, const std::string& v) { sqlite3_bind_blob64(s_, i, v.data(), v.size(), SQLITE_TRANSIENT); return *this; }
    std::string col_blob(int i) {
        const auto* data = static_cast<const char*>(sqlite3_column_blob(s_, i));
        return data ? std::string(data, sqlite3_column_bytes(s_, i)) : std::string{};
    }
    Stmt& real(int i, double v) { sqlite3_bind_double(s_, i, v); return *this; }
    Stmt& integer(int i, long long v) { sqlite3_bind_int64(s_, i, v); return *this; }
    void reset() {
        sqlite3_reset(s_);
        sqlite3_clear_bindings(s_);
    }
    bool step() {
        int rc = sqlite3_step(s_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        check_pressure(rc);
        throw std::runtime_error(std::string("state: ") + sqlite3_errmsg(sqlite3_db_handle(s_)));
    }
    std::string col_text(int i) {
        const unsigned char* t = sqlite3_column_text(s_, i);
        return t ? reinterpret_cast<const char*>(t) : "";
    }
    double col_real(int i) { return sqlite3_column_double(s_, i); }
    long long col_int(int i) { return sqlite3_column_int64(s_, i); }

private:
    sqlite3_stmt* s_ = nullptr;
};

}  // namespace

void State::prepare_directory(const std::string& directory, bool create, const std::string& purpose) {
    struct stat st;
    if (create && ::lstat(directory.c_str(), &st) != 0) make_dirs(directory, 0700);
    if (::lstat(directory.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode))
        throw std::runtime_error(purpose + " " + directory + " is not a real directory");
    if ((st.st_mode & 077) || st.st_uid != ::getuid())
        throw std::runtime_error(purpose + " " + directory + " must be owned by this user and mode 0700");
}

int State::initial_page_bytes() {
    const auto size = env("GHIMERA_STATE_PAGE_BYTES");
    if (size.empty() || size == "512") return 512;
    if (size == "1024") return 1024;
    if (size == "2048") return 2048;
    if (size == "4096") return 4096;
    throw DatabaseError("GHIMERA_STATE_PAGE_BYTES must be 512, 1024, 2048 or 4096");
}

// SQLite's default escalating pauses can skip every gap between short
// controller and publisher commits. Compete for the first few gaps and
// back off on genuinely long transactions, keeping the five-second limit.
static int retry_writer(void*, int tries) noexcept {
    using Clock = std::chrono::steady_clock;
    static thread_local Clock::time_point deadline;
    const auto now = Clock::now();
    if (!tries) deadline = now + std::chrono::seconds(5);
    if (now >= deadline) return 0;
    const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
    const auto delay = tries < 24 ? 150 : tries < 96 ? 500 : tries < 192 ? 1000 : 5000;
    ::usleep(static_cast<useconds_t>(std::min<long long>(remaining.count(), delay)));
    return 1;
}

State::State(const std::string& directory, bool create, bool read_only) {
    prepare_directory(directory, create);
    if (!read_only) require_unfenced(directory);
    std::string path = directory + "/watch-state.sqlite3";
    wal_path_ = path + "-wal";
    struct stat fst;
    bool fresh = ::lstat(path.c_str(), &fst) != 0;
    if (!fresh && S_ISLNK(fst.st_mode)) throw std::runtime_error("watch state file is a symlink");
    const int page_bytes = fresh && !read_only ? initial_page_bytes() : 0;
    const int access = read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    const int opened = sqlite3_open_v2(path.c_str(), &db_, access | SQLITE_OPEN_FULLMUTEX, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> initializing(db_, sqlite3_close);
    if (opened != SQLITE_OK)
        throw std::runtime_error("cannot open watch state " + path);
    if (sqlite3_busy_handler(db_, retry_writer, nullptr) != SQLITE_OK)
        throw DatabaseError("cannot configure collector storage contention limits");
    outbox::install(db_);
    if (!read_only) {
        if (fresh) ::chmod(path.c_str(), 0600);
        // Small frames limit amplification on the many short admission and debit records.
        // Leave existing page sizes intact. Target roughly 2 MiB per passive checkpoint.
        if (fresh) exec(("PRAGMA page_size=" + std::to_string(page_bytes)).c_str());
        exec("PRAGMA journal_mode=WAL");
        exec("PRAGMA synchronous=FULL");
        exec("PRAGMA journal_size_limit=2097152");
        {
            Stmt page(db_, "PRAGMA page_size");
            if (!page.step() || page.col_int(0) < 512) throw DatabaseError("unknown state page size");
            exec(("PRAGMA wal_autocheckpoint=" + std::to_string((2 << 20) / page.col_int(0))).c_str());
        }
        // Schema installation and upgrades share one durable commit. An interruption
        // leaves either the previous schema or the complete new one.
        transaction([&] {
            // With 512-byte pages the extra primary key index costs more than
            // the overflow pages. Retain the existing layout on every upgrade.
            if (page_bytes == 512) exec((std::string(control_table) + " WITHOUT ROWID").c_str());
            else exec(control_table);
            exec(kSchema);
            if (!has_column("native_outbox", "item_total")) exec("ALTER TABLE native_outbox ADD COLUMN item_total INTEGER");
            if (!has_column("native_outbox", "private_mission"))
                exec("ALTER TABLE native_outbox ADD COLUMN private_mission INTEGER NOT NULL DEFAULT 0"
                     " CHECK(private_mission IN (0, 1))");
            if (!has_column("native_outbox", "publication_pin"))
                exec("ALTER TABLE native_outbox ADD COLUMN publication_pin TEXT NOT NULL DEFAULT ''");
            if (!has_column("pages", "response_url"))
                exec("ALTER TABLE pages ADD COLUMN response_url TEXT NOT NULL DEFAULT ''");
            if (!has_column("native_publisher_sitemaps", "validator_binding"))
                exec("ALTER TABLE native_publisher_sitemaps ADD COLUMN validator_binding TEXT NOT NULL DEFAULT ''");
        });
    }
    initializing.release();
}

State::~State() {
    if (db_) sqlite3_close(db_);
}

JournalUsage State::journal() {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    struct stat info{};
    if (::lstat(wal_path_.c_str(), &info) != 0) return {0, errno != ENOENT};
    if (!S_ISREG(info.st_mode)) return {0, true};
    if (info.st_size < JournalUsage::pressure_bytes) pinned_ = false;
    else if (sqlite3_get_autocommit(db_) && !sqlite3_db_readonly(db_, "main")) {
        // File length includes reusable frames. A reader can pin the end of the
        // log even when nearly every page has already reached the main file.
        int frames = -1, copied = -1;
        const int rc = sqlite3_wal_checkpoint_v2(db_, "main", SQLITE_CHECKPOINT_PASSIVE, &frames, &copied);
        pinned_ = rc != SQLITE_OK || frames < 0 || copied < frames;
    }
    return {info.st_size, pinned_};
}

void State::exec(const char* sql) {
    char* err = nullptr;
    if (const auto code = sqlite3_exec(db_, sql, nullptr, nullptr, &err); code != SQLITE_OK) {
        std::string msg = err ? err : "error";
        sqlite3_free(err);
        check_pressure(code);
        throw std::runtime_error("state: " + msg);
    }
}

std::optional<SeenItem> State::item(const std::string& watch_id, const std::string& key) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT item_id, url, etag, last_modified, content_sha256, version, first_seen, last_seen, revisits, last_changed"
                " FROM items WHERE watch_id=? AND item_key=?");
    s.text(1, watch_id).text(2, key);
    if (!s.step()) return std::nullopt;
    SeenItem it;
    it.item_id = s.col_text(0);
    it.url = s.col_text(1);
    it.etag = s.col_text(2);
    it.last_modified = s.col_text(3);
    it.content_sha256 = s.col_text(4);
    it.version = static_cast<int>(s.col_int(5));
    it.first_seen = s.col_real(6);
    it.last_seen = s.col_real(7);
    it.revisits = static_cast<int>(s.col_int(8));
    it.last_changed = s.col_real(9);
    return it;
}

bool State::has_items(const std::string& watch_id) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT 1 FROM items WHERE watch_id=? LIMIT 1");
    return stmt.text(1, watch_id).step();
}

long long State::item_count(const std::string& watch_id) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt count(db_, "SELECT count(*) FROM items WHERE watch_id=?");
    count.text(1, watch_id).step();
    return count.col_int(0);
}

std::vector<std::pair<std::string, int>> State::item_versions(const std::string& watch_id, const std::string& after, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT item_key,version FROM items WHERE watch_id=? AND item_key>? ORDER BY item_key LIMIT ?");
    stmt.text(1, watch_id).text(2, after).integer(3, limit);
    std::vector<std::pair<std::string, int>> rows;
    while (stmt.step()) rows.emplace_back(stmt.col_text(0), static_cast<int>(stmt.col_int(1)));
    return rows;
}

std::set<std::string> State::known_keys(const std::string& watch_id, const std::vector<std::string>& keys) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::set<std::string> known;
    Stmt one(db_, "SELECT 1 FROM items WHERE watch_id=? AND item_key=?");
    for (const auto& k : keys) {
        one.text(1, watch_id).text(2, k);
        if (one.step()) known.insert(k);
        one.reset();
    }
    return known;
}

void State::save_item(const std::string& watch_id, const std::string& key, const std::string& item_id,
                      const std::string& url, const std::string& etag, const std::string& last_modified,
                      const std::string& content_sha256, int version, double now, bool changed, bool revisited) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_,
           "INSERT INTO items (watch_id, item_key, item_id, url, etag, last_modified, content_sha256, version,"
           " first_seen, last_seen, last_changed, revisits) VALUES (?,?,?,?,?,?,?,?,?,?,?,0)"
           " ON CONFLICT (watch_id, item_key) DO UPDATE SET url=excluded.url, etag=excluded.etag,"
           " last_modified=excluded.last_modified, content_sha256=excluded.content_sha256, version=excluded.version,"
           " last_seen=excluded.last_seen,"
           " last_changed=CASE WHEN ? THEN excluded.last_changed ELSE items.last_changed END,"
           " revisits=items.revisits + ?");
    s.text(1, watch_id).text(2, key).text(3, item_id).text(4, url).text(5, etag).text(6, last_modified)
        .text(7, content_sha256).integer(8, version).real(9, now).real(10, now).real(11, now)
        .integer(12, changed ? 1 : 0).integer(13, revisited ? 1 : 0);
    s.step();
}

std::vector<std::string> State::due_revisits(const std::string& watch_id, const std::string& site_id,
                                             const std::vector<int>& ages, double now, int limit,
                                             const std::function<bool(const std::string&, const std::string&)>& eligible,
                                             AdaptiveRevisit adaptive) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::vector<std::string> due;
    if (adaptive) {
        Stmt rows(db_, "SELECT item_key,url,last_seen,last_changed FROM items WHERE watch_id=? AND item_key>=?"
                       " AND item_key<? AND last_seen<=? ORDER BY last_seen,item_key");
        rows.text(1, watch_id).text(2, site_id + ":").text(3, site_id + ";").real(4, now - adaptive.minimum);
        while (static_cast<int>(due.size()) < limit && rows.step()) {
            if (adaptive.next(rows.col_real(2), rows.col_real(3)) > now) continue;
            if (!eligible || eligible(rows.col_text(0), rows.col_text(1))) due.push_back(rows.col_text(1));
        }
        return due;
    }
    if (ages.empty()) return due;
    const Revisit revisit(ages);
    Stmt s(db_, "SELECT url, first_seen, revisits, item_key FROM items WHERE watch_id=? AND item_key >= ? AND item_key < ?"
                " AND revisits < ? ORDER BY first_seen");
    s.text(1, watch_id).text(2, site_id + ":").text(3, site_id + ";").integer(4, static_cast<long long>(ages.size()));
    while (s.step()) {
        double first = s.col_real(1);
        long long done = s.col_int(2);
        if (revisit.due(first, done, now)) {
            auto url = s.col_text(0);
            if (!eligible || eligible(s.col_text(3), url)) due.push_back(std::move(url));
        }
        if (static_cast<int>(due.size()) >= limit) break;
    }
    return due;
}

void State::touch_item(const std::string& watch_id, const std::string& key, double now, bool revisited) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "UPDATE items SET last_seen=?, revisits=revisits + ? WHERE watch_id=? AND item_key=?");
    s.real(1, now).integer(2, revisited ? 1 : 0).text(3, watch_id).text(4, key);
    s.step();
}

void State::finish_revisits(const std::string& watch_id, const std::string& key, int ages) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "UPDATE items SET revisits=max(revisits, ?) WHERE watch_id=? AND item_key=?");
    s.integer(1, ages).text(2, watch_id).text(3, key);
    s.step();
}

std::optional<PageValidators> State::page(const std::string& url) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT etag, last_modified, body_sha256, response_url FROM pages WHERE url=?");
    s.text(1, url);
    if (!s.step()) return std::nullopt;
    return PageValidators{s.col_text(0), s.col_text(1), s.col_text(2), s.col_text(3)};
}

void State::save_page(const std::string& url, const std::string& etag, const std::string& last_modified,
                      const std::string& body_sha256, double now, const std::string& response_url) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO pages (url, etag, last_modified, body_sha256, checked_at, response_url) VALUES (?,?,?,?,?,?)"
                " ON CONFLICT (url) DO UPDATE SET etag=excluded.etag, last_modified=excluded.last_modified,"
                " body_sha256=excluded.body_sha256, checked_at=excluded.checked_at, response_url=excluded.response_url");
    s.text(1, url).text(2, etag).text(3, last_modified).text(4, body_sha256).real(5, now).text(6, response_url);
    s.step();
}

void State::record_request(const std::string& host, double now) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt a(db_, "INSERT INTO requests (host, at) VALUES (?, ?)");
    a.text(1, host).real(2, now);
    a.step();
    // Expiration needs a scan across hosts. The rolling hourly cap itself
    // uses the host/time index and remains exact between sweeps.
    if (now >= next_request_cleanup_ || now + 60 < next_request_cleanup_) {
        Stmt b(db_, "DELETE FROM requests WHERE at < ?");
        b.real(1, now - 7200.0);
        b.step();
        next_request_cleanup_ = now + 60;
    }
}

int State::requests_since(const std::string& host, double since) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT count(*) FROM requests WHERE host=? AND at>=?");
    s.text(1, host).real(2, since);
    s.step();
    return static_cast<int>(s.col_int(0));
}

HostState State::host(const std::string& host) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT cooldown_until, blocked_reason, blocked_status FROM hosts WHERE host=?");
    s.text(1, host);
    if (!s.step()) return HostState{};
    return HostState{s.col_real(0), s.col_text(1), static_cast<int>(s.col_int(2))};
}

void State::cool(const std::string& host, double until) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO hosts (host, cooldown_until) VALUES (?, ?) ON CONFLICT (host)"
                " DO UPDATE SET cooldown_until=max(hosts.cooldown_until, excluded.cooldown_until)");
    s.text(1, host).real(2, until);
    s.step();
}

void State::block(const std::string& host, const std::string& reason, int status, double now, double until) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO hosts (host, cooldown_until, blocked_reason, blocked_status, blocked_at) VALUES (?,?,?,?,?)"
                " ON CONFLICT (host) DO UPDATE SET cooldown_until=max(hosts.cooldown_until, excluded.cooldown_until),"
                " blocked_reason=excluded.blocked_reason, blocked_status=excluded.blocked_status,"
                " blocked_at=excluded.blocked_at");
    s.text(1, host).real(2, until).text(3, reason).integer(4, status).real(5, now);
    s.step();
}

void State::unblock(const std::string& host, bool at_once) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, at_once ? "UPDATE hosts SET blocked_reason='', blocked_status=0, cooldown_until=0 WHERE host=?"
                        : "UPDATE hosts SET blocked_reason='', blocked_status=0 WHERE host=?");
    s.text(1, host);
    s.step();
}

std::optional<std::string> State::cursor(const std::string& watch_id, const std::string& site_id) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT next_url FROM cursors WHERE watch_id=? AND site_id=?");
    s.text(1, watch_id).text(2, site_id);
    if (!s.step()) return std::nullopt;
    return s.col_text(0);
}

void State::set_cursor(const std::string& watch_id, const std::string& site_id, const std::string& next_url) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO cursors (watch_id, site_id, next_url) VALUES (?,?,?)"
                " ON CONFLICT (watch_id, site_id) DO UPDATE SET next_url=excluded.next_url");
    s.text(1, watch_id).text(2, site_id).text(3, next_url);
    s.step();
}

bool State::index_first(const std::string& watch, const std::string& site) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT index_first FROM native_index_turns WHERE watch_id=? AND site_id=?");
    s.text(1, watch).text(2, site);
    return s.step() && s.col_int(0) != 0;
}

void State::set_index_first(const std::string& watch, const std::string& site, bool index_first) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO native_index_turns(watch_id,site_id,index_first) VALUES(?,?,?)"
                " ON CONFLICT(watch_id,site_id) DO UPDATE SET index_first=excluded.index_first");
    s.text(1, watch).text(2, site).integer(3, index_first);
    s.step();
}

bool State::watch_frontier_full(const std::string& watch, const std::string& site) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt stmt(db_, "SELECT 1 FROM native_watch_leads WHERE watch_id=? AND site_id=? LIMIT 1 OFFSET ?");
    return stmt.text(1, watch).text(2, site).integer(3, publisher_frontier_limit - 1).step();
}

void State::queue_watch_leads(const std::string& watch, const std::string& site,
                             std::span<const PublisherLead> leads, double now) {
    if (leads.empty()) return;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const auto queue = [&] {
        Stmt stmt(db_, "INSERT INTO native_watch_leads(watch_id,site_id,url,title,published,discovered_at)"
                       " VALUES(?,?,?,?,?,?) ON CONFLICT(watch_id,site_id,url) DO UPDATE SET published=excluded.published"
                       " WHERE excluded.published<>'' AND excluded.published<>native_watch_leads.published");
        for (const auto& [url, title, date] : leads) {
            stmt.text(1, watch).text(2, site).text(3, url).text(4, title).text(5, date).real(6, now).step();
            stmt.reset();
        }
    };
    if (sqlite3_get_autocommit(db_)) transaction(queue);
    else queue();
}

std::vector<State::PublisherLead> State::pending_watch_leads(const std::string& watch, const std::string& site, int limit) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt stmt(db_, "SELECT url,title,published FROM native_watch_leads WHERE watch_id=? AND site_id=?"
                   " ORDER BY max(discovered_at,attempted_at),attempted_at != 0,id LIMIT ?");
    stmt.text(1, watch).text(2, site).integer(3, limit);
    std::vector<PublisherLead> leads;
    while (stmt.step()) leads.emplace_back(stmt.col_text(0), stmt.col_text(1), stmt.col_text(2));
    return leads;
}

void State::attempt_watch_lead(const std::string& watch, const std::string& site, const std::string& url, double now) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt stmt(db_, "UPDATE native_watch_leads SET attempted_at=? WHERE watch_id=? AND site_id=? AND url=?");
    stmt.real(1, now).text(2, watch).text(3, site).text(4, url).step();
}

void State::finish_watch_lead(const std::string& watch, const std::string& site, const std::string& url) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt stmt(db_, "DELETE FROM native_watch_leads WHERE watch_id=? AND site_id=? AND url=?");
    stmt.text(1, watch).text(2, site).text(3, url).step();
}

void State::queue_index_files(const std::string& watch, const std::string& site, const std::string& pointer,
                             const std::vector<IndexWindow>& files) {
    if (files.empty()) return;
    transaction([&] {
        Stmt stmt(db_, "INSERT INTO native_index_files(watch_id,site_id,pointer_url,url,named) VALUES(?,?,?,?,?)"
                       " ON CONFLICT(watch_id,site_id,url) DO UPDATE SET named=1"
                       " WHERE excluded.named=1 AND native_index_files.done=0 AND native_index_files.named=0");
        for (const auto& file : files) {
            stmt.text(1, watch).text(2, site).text(3, pointer).text(4, file.url).integer(5, file.named ? 1 : 0).step();
            stmt.reset();
        }
    });
}

std::vector<IndexFile> State::pending_index_files(const std::string& watch, const std::string& site,
                                                     const std::string& pointer, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT id,url,attempted_at,named FROM native_index_files WHERE watch_id=? AND site_id=? AND pointer_url=? AND done=0"
                   " ORDER BY attempted_at,named DESC,id LIMIT ?");
    stmt.text(1, watch).text(2, site).text(3, pointer).integer(4, limit);
    std::vector<IndexFile> result;
    while (stmt.step()) result.push_back({stmt.col_int(0), stmt.col_text(1), stmt.col_real(2), stmt.col_int(3) != 0});
    return result;
}

void State::attempt_index_file(const std::string& watch, const std::string& site, const std::string& file, double now) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE native_index_files SET attempted_at=? WHERE watch_id=? AND site_id=? AND url=?");
    stmt.real(1, now).text(2, watch).text(3, site).text(4, file).step();
}

bool State::finish_index_file(const std::string& watch, const std::string& site, const std::string& pointer,
                              const std::string& file, const std::string& sha256,
                              const std::vector<std::string>& links, double now,
                              const std::function<bool()>& cancelled) {
    struct Cancelled {};
    const auto check = [&] { if (cancelled && cancelled()) throw Cancelled{}; };
    try {
        transaction([&] {
            Stmt link(db_, "INSERT INTO native_index_links"
                           "(watch_id,site_id,url,pointer_url,file_url,file_sha256,discovered_at) VALUES(?,?,?,?,?,?,?)"
                           " ON CONFLICT(watch_id,site_id,url) DO NOTHING");
            for (const auto& url : links) {
                check();
                link.text(1, watch).text(2, site).text(3, url).text(4, pointer).text(5, file).text(6, sha256).real(7, now).step();
                link.reset();
            }
            check();
            Stmt done(db_, "UPDATE native_index_files SET done=1 WHERE watch_id=? AND site_id=? AND url=?");
            done.text(1, watch).text(2, site).text(3, file).step();
            check();
        });
    } catch (const Cancelled&) {
        return false;
    }
    return true;
}

int State::pending_index_count(const std::string& watch, const std::string& site, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT count(*) FROM (SELECT 1 FROM native_index_links WHERE watch_id=? AND site_id=? LIMIT ?)");
    stmt.text(1, watch).text(2, site).integer(3, limit).step();
    return static_cast<int>(stmt.col_int(0));
}

bool State::index_backlog_full(const std::string& watch, const std::string& site, int item_limit) {
    // Apply backpressure before expanding another archive. An archive already read stays whole.
    constexpr int backlog_limit = 50'000;
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT CASE WHEN EXISTS(SELECT 1 FROM native_index_links"
                   " WHERE watch_id=? AND site_id=? AND attempted_at=0 LIMIT 1 OFFSET ?)"
                   " THEN 1 ELSE EXISTS(SELECT 1 FROM native_index_links"
                   " WHERE watch_id=? AND site_id=? LIMIT 1 OFFSET ?) END");
    stmt.text(1, watch).text(2, site).integer(3, item_limit - 1)
        .text(4, watch).text(5, site).integer(6, backlog_limit - 1).step();
    return stmt.col_int(0) != 0;
}

std::vector<IndexLink> State::pending_index_links(const std::string& watch, const std::string& site, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    // An unsuccessful attempt returns the link to the queue behind leads already waiting.
    Stmt stmt(db_, "SELECT url,pointer_url,file_url,file_sha256,discovered_at FROM native_index_links"
                   " WHERE watch_id=? AND site_id=?"
                   " ORDER BY max(discovered_at,attempted_at),attempted_at != 0,id LIMIT ?");
    stmt.text(1, watch).text(2, site).integer(3, limit);
    std::vector<IndexLink> result;
    while (stmt.step()) result.push_back({stmt.col_text(0), stmt.col_text(1), stmt.col_text(2),
                                         stmt.col_text(3), stmt.col_real(4)});
    return result;
}

void State::attempt_index_link(const std::string& watch, const std::string& site, const std::string& url, double now) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE native_index_links SET attempted_at=? WHERE watch_id=? AND site_id=? AND url=?");
    stmt.real(1, now).text(2, watch).text(3, site).text(4, url).step();
}

void State::finish_index_link(const std::string& watch, const std::string& site, const std::string& url) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "DELETE FROM native_index_links WHERE watch_id=? AND site_id=? AND url=?");
    stmt.text(1, watch).text(2, site).text(3, url).step();
}

std::optional<ConversationState> State::conversation(const std::string& watch_id, const std::string& key) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT post_count, last_version, first_seen, closed FROM native_conversations WHERE watch_id=? AND item_key=?");
    s.text(1, watch_id).text(2, key);
    if (!s.step()) return std::nullopt;
    return ConversationState{static_cast<int>(s.col_int(0)), static_cast<int>(s.col_int(1)), s.col_real(2), s.col_int(3) != 0};
}

void State::save_conversation(const std::string& watch_id, const std::string& key, const ConversationState& c) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO native_conversations (watch_id, item_key, post_count, last_version, first_seen, closed)"
                " VALUES (?,?,?,?,?,?) ON CONFLICT (watch_id, item_key) DO UPDATE SET post_count=excluded.post_count,"
                " last_version=excluded.last_version, closed=excluded.closed");
    s.text(1, watch_id).text(2, key).integer(3, c.post_count).integer(4, c.last_version).real(5, c.first_seen)
        .integer(6, c.closed ? 1 : 0);
    s.step();
}

std::optional<SeenPost> State::post(const std::string& conversation_id, const std::string& post_key) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT item_id, content_sha256, version, n, payload FROM native_posts WHERE conversation_id=? AND post_key=?");
    s.text(1, conversation_id).text(2, post_key);
    if (!s.step()) return std::nullopt;
    return SeenPost{s.col_text(0), s.col_text(1), static_cast<int>(s.col_int(2)), static_cast<int>(s.col_int(3)), s.col_text(4)};
}

void State::save_post(const std::string& conversation_id, const std::string& post_key, const SeenPost& p, double now) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO native_posts (conversation_id, post_key, item_id, content_sha256, version, first_seen, n, payload)"
                " VALUES (?,?,?,?,?,?,?,?) ON CONFLICT (conversation_id, post_key) DO UPDATE SET"
                " content_sha256=excluded.content_sha256, version=excluded.version, n=excluded.n, payload=excluded.payload");
    s.text(1, conversation_id).text(2, post_key).text(3, p.item_id).text(4, p.content_sha256).integer(5, p.version).real(6, now)
        .integer(7, p.n).text(8, p.payload);
    s.step();
}

std::vector<SeenPost> State::posts_of(const std::string& conversation_id) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::vector<SeenPost> out;
    Stmt s(db_, "SELECT item_id, content_sha256, version, n, payload FROM native_posts WHERE conversation_id=? ORDER BY n, first_seen");
    s.text(1, conversation_id);
    while (s.step())
        out.push_back(SeenPost{s.col_text(0), s.col_text(1), static_cast<int>(s.col_int(2)), static_cast<int>(s.col_int(3)), s.col_text(4)});
    return out;
}

bool State::has_numbered_posts_through(const std::string& conversation_id, int last_post) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    // A numbered tail uses the decimal post number as its key. Read the primary-key index only.
    Stmt s(db_, "SELECT count(*) FROM native_posts WHERE conversation_id=? AND CAST(post_key AS INTEGER) BETWEEN 1 AND ?");
    s.text(1, conversation_id).integer(2, last_post);
    return s.step() && s.col_int(0) == last_post;
}

std::optional<std::string> State::control_get(const std::string& kind, const std::string& key) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT value FROM native_control WHERE kind=? AND id=?");
    stmt.text(1, kind).text(2, key);
    if (!stmt.step()) return std::nullopt;
    return stmt.col_text(0);
}

void State::control_set(const std::string& kind, const std::string& key, const std::string& value) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "INSERT INTO native_control(kind,id,value) VALUES(?,?,?)"
                   " ON CONFLICT(kind,id) DO UPDATE SET value=excluded.value WHERE value<>excluded.value");
    stmt.text(1, kind).text(2, key).text(3, value).step();
}

void State::control_erase(const std::string& kind, const std::string& key) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "DELETE FROM native_control WHERE kind=? AND id=?");
    stmt.text(1, kind).text(2, key).step();
}

void State::control_clear(const std::string& kind) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "DELETE FROM native_control WHERE kind=?");
    stmt.text(1, kind).step();
}

// One ordered, bounded read instead of preparing two extra statements per thread.
// Use the same key order and exclusive cursor as control_list.
std::vector<State::PendingGrowth> State::pending_growth(const std::string& watch, const std::string& after, int limit) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt rows(db_, R"SQL(
        SELECT p.id,p.value,i.item_key IS NOT NULL,coalesce(c.closed,0),i.revisits,
               coalesce(c.post_count,-1),i.first_seen,i.last_seen
        FROM native_control AS p
        LEFT JOIN items AS i ON i.watch_id=? AND i.item_key=p.id
        LEFT JOIN native_conversations AS c ON c.watch_id=? AND c.item_key=p.id
        WHERE p.kind=? AND p.id>? ORDER BY p.id LIMIT ?
    )SQL");
    rows.text(1, watch).text(2, watch).text(3, "forum_growth:" + watch).text(4, after).integer(5, limit);
    std::vector<PendingGrowth> result;
    while (rows.step()) {
        result.push_back({rows.col_text(0), rows.col_text(1), rows.col_int(2) != 0, rows.col_int(3) != 0,
                          static_cast<int>(rows.col_int(4)), static_cast<int>(rows.col_int(5)), rows.col_real(6), rows.col_real(7)});
    }
    return result;
}

std::vector<std::pair<std::string, std::string>> State::control_list(
    const std::string& kind, const std::string& after, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT id,value FROM native_control WHERE kind=? AND id>? ORDER BY id LIMIT ?");
    stmt.text(1, kind).text(2, after).integer(3, limit);
    std::vector<std::pair<std::string, std::string>> result;
    while (stmt.step()) result.emplace_back(stmt.col_text(0), stmt.col_text(1));
    return result;
}

void State::visit_saved_collections(const SavedCollection& visit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt rows(db_, R"SQL(
        SELECT c.id, c.value, current.value, pending.value, active.value
        FROM native_control AS c
        LEFT JOIN native_control AS current
          ON current.kind = CASE WHEN json_extract(c.value,'$.max_items')>0
               THEN 'watch_request_specs' ELSE 'revision:'||json_extract(c.value,'$.configuration_id') END
          AND current.id = CASE WHEN json_extract(c.value,'$.max_items')>0
               THEN c.id ELSE json_extract(c.value,'$.revision') END
        LEFT JOIN native_control AS pending
          ON pending.kind='revision:'||json_extract(c.value,'$.configuration_id')
          AND pending.id=json_extract(c.value,'$.pending_revision')
        LEFT JOIN native_control AS active
          ON active.kind='runs:'||c.id AND active.id=json_extract(c.value,'$.active_run')
        WHERE c.kind='collections' AND (
            json_extract(c.value,'$.state') IN ('active','paused','awaiting_round','queued','running','completing')
            OR (json_type(c.value,'$.active_run')='text' AND json_extract(c.value,'$.state')<>'cancelling'))
        ORDER BY c.id
    )SQL");
    while (rows.step())
        visit(rows.col_text(0), rows.col_text(1), rows.col_text(2), rows.col_text(3), rows.col_text(4));
}

std::vector<std::string> State::control_due(double now, const std::string& after, PendingCollections pending) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    static constexpr auto timers =
        "SELECT id FROM native_control INDEXED BY native_control_timed WHERE " GHN_CONTROL_TIMED " AND id>?1"
        " AND (" GHN_CONTROL_DUE ")<=?2"
        " UNION SELECT substr(kind,6) AS id FROM native_control INDEXED BY native_control_capture_deadlines"
        " WHERE " GHN_CONTROL_QUEUED_CAPTURE " AND substr(kind,6)>?1 AND " GHN_CONTROL_CAPTURE_DEADLINE "<=?2";
    static const std::string timed_only = std::string(timers) + " ORDER BY id LIMIT 100";
    static const std::string timed_and_pending = std::string(timers) +
        " UNION SELECT id FROM native_control INDEXED BY native_control_pending WHERE " GHN_CONTROL_PENDING " AND id>?1"
        " AND (?3='' OR json_extract(value,'$.mode')=?3) ORDER BY id LIMIT 100";
    Stmt stmt(db_, (pending == PendingCollections::none ? timed_only : timed_and_pending).c_str());
    stmt.text(1, after).real(2, now);
    if (pending != PendingCollections::none) {
        const char* mode = pending == PendingCollections::standing ? "standing" :
                           pending == PendingCollections::missions ? "mission" : "";
        stmt.text(3, mode);
    }
    std::vector<std::string> result;
    while (stmt.step()) result.push_back(stmt.col_text(0));
    return result;
}

bool State::capture_revalidated(const std::string& collection, const std::string& site, const std::string& url) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT 1 FROM native_control INDEXED BY native_control_revalidated WHERE " GHN_CONTROL_REVALIDATED
                   " AND kind=? AND " GHN_CONTROL_CAPTURE_SITE "=? AND " GHN_CONTROL_CAPTURE_URL "=? LIMIT 1");
    stmt.text(1, "runs:" + collection).text(2, site).text(3, url);
    return stmt.step();
}

#undef GHN_CONTROL_PENDING
#undef GHN_CONTROL_TIMED
#undef GHN_CONTROL_DUE
#undef GHN_CONTROL_QUEUED_CAPTURE
#undef GHN_CONTROL_CAPTURE_DEADLINE
#undef GHN_CONTROL_CAPTURE_SITE
#undef GHN_CONTROL_CAPTURE_URL
#undef GHN_CONTROL_REVALIDATED

long long State::publisher_pending(const std::string& watch, const std::string& site) {
    Stmt count(db_, "SELECT (SELECT count(*) FROM native_publisher_leads WHERE watch_id=?1 AND site_id=?2)"
                    "     + (SELECT count(*) FROM native_publisher_sitemaps WHERE watch_id=?1 AND site_id=?2"
                    "        AND (pending=1 OR retry=1))");
    count.text(1, watch).text(2, site).step();
    return count.col_int(0);
}

bool State::queue_publisher_leads(const std::string& watch, const std::string& site,
                                 const std::vector<PublisherLead>& leads) {
    if (leads.empty()) return true;
    std::lock_guard<std::recursive_mutex> guard(mu_);
    bool saved = false;
    auto queue = [&] {
        const auto room = publisher_frontier_limit - publisher_pending(watch, site);
        if (room < 0) return;
        if (static_cast<long long>(leads.size()) > room) {
            Stmt exists(db_, "SELECT 1 FROM native_publisher_leads WHERE watch_id=? AND site_id=? AND url=?");
            std::set<std::string> novel;
            for (const auto& [url, title, date] : leads) {
                if (!exists.text(1, watch).text(2, site).text(3, url).step()) novel.insert(url);
                exists.reset();
                if (static_cast<long long>(novel.size()) > room) return;
            }
        }
        Stmt insert(db_, "INSERT INTO native_publisher_leads(watch_id,site_id,url,title,published) VALUES(?,?,?,?,?)"
                         " ON CONFLICT(watch_id,site_id,url) DO UPDATE SET"
                         " title=coalesce(nullif(excluded.title,''),title),"
                         " published=coalesce(nullif(excluded.published,''),published)");
        for (const auto& [url, title, date] : leads) {
            insert.text(1, watch).text(2, site).text(3, url).text(4, title).text(5, date).step();
            insert.reset();
        }
        saved = true;
    };
    if (sqlite3_get_autocommit(db_)) transaction(queue);
    else queue();
    return saved;
}

std::vector<State::PublisherLead> State::publisher_leads(const std::string& watch, const std::string& site, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT url,title,published FROM native_publisher_leads WHERE watch_id=? AND site_id=?"
                   " ORDER BY attempted_at,id LIMIT ?");
    stmt.text(1, watch).text(2, site).integer(3, limit);
    std::vector<PublisherLead> leads;
    while (stmt.step()) leads.emplace_back(stmt.col_text(0), stmt.col_text(1), stmt.col_text(2));
    return leads;
}

void State::attempt_publisher_lead(const std::string& watch, const std::string& site, const std::string& url, double now) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE native_publisher_leads SET attempted_at=? WHERE watch_id=? AND site_id=? AND url=?");
    stmt.real(1, now).text(2, watch).text(3, site).text(4, url).step();
}

void State::finish_publisher_lead(const std::string& watch, const std::string& site, const std::string& url) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "DELETE FROM native_publisher_leads WHERE watch_id=? AND site_id=? AND url=?");
    stmt.text(1, watch).text(2, site).text(3, url).step();
}

State::PublisherCommentQueue State::queue_publisher_comment_page(const std::string& scope, const std::string& article,
                                                                  json::Value progress, double due,
                                                                  const std::string& cursor_scope,
                                                                  const std::string& cursor_prefix) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt held(db_, "SELECT progress,due FROM native_publisher_comment_pages WHERE scope=? AND article=?");
    if (held.text(1, scope).text(2, article).step()) {
        auto saved = json::parse(held.col_text(0));
        const auto previous_page = saved.str("next");
        if (saved.str("revision") == progress.str("revision") && saved.str("root") == progress.str("root")) {
            const auto entry = progress.str("entry");
            const auto* visited = saved.find("visited");
            if (!saved.has("entry")) {
                const bool first_page_seen = visited && std::ranges::find(visited->as_array(), json::Value(sha256_hex(entry))) !=
                    visited->as_array().end();
                if (previous_page == entry || first_page_seen) {
                    // A legacy continuation can record the first page without saving its entry URL.
                    saved.set("entry", entry);
                    save_publisher_comment_page(scope, article, json::dump(saved), held.col_real(1));
                    return {true, {}};
                }
            }
            if (saved.str("entry", previous_page) == entry) {
                if (saved.has("replacement_entry")) {
                    saved.erase("replacement_entry");
                    save_publisher_comment_page(scope, article, json::dump(saved), held.col_real(1));
                }
                return {true, {}};
            }
            const bool partial_page = !cursor_scope.empty() &&
                control_get(cursor_scope, cursor_prefix + sha256_hex(previous_page)).has_value();
            if ((visited && !visited->as_array().empty()) || partial_page) {
                // Finish an admitted scan before starting the newly advertised one.
                if (saved.str("replacement_entry") != entry) {
                    saved.set("replacement_entry", entry);
                    save_publisher_comment_page(scope, article, json::dump(saved), held.col_real(1));
                }
                return {true, {}};
            }
        }
        if (const auto* anchor = saved.find("started_at"); anchor && anchor->is_number() && progress.has("started_at"))
            progress.set("started_at", anchor->as_number());
        save_publisher_comment_page(scope, article, json::dump(progress), due);
        return {true, previous_page};
    }
    Stmt count(db_, "SELECT (SELECT count(*) FROM native_publisher_comment_pages WHERE scope=?1)"
                    " + (SELECT count(*) FROM native_publisher_comment_retained WHERE scope=?1)");
    count.text(1, scope).step();
    if (count.col_int(0) >= publisher_frontier_limit) return {false, {}};
    Stmt insert(db_, "INSERT INTO native_publisher_comment_pages(scope,article,due,progress) VALUES(?,?,?,?)");
    insert.text(1, scope).text(2, article).real(3, due).text(4, json::dump(progress)).step();
    return {true, {}};
}

std::vector<State::PublisherCommentJob> State::due_publisher_comment_pages(
    const std::string& scope, double now, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, R"SQL(
        WITH primary_jobs AS (
            SELECT article,progress,due,0 AS retained_id FROM native_publisher_comment_pages
            WHERE scope=?1 AND due<=?2 ORDER BY due,article LIMIT ?3
        ), retained_jobs AS (
            SELECT article,progress,due,id AS retained_id FROM native_publisher_comment_retained
            WHERE scope=?1 AND due<=?2 ORDER BY due,id LIMIT ?3
        )
        SELECT article,progress,due,retained_id FROM primary_jobs UNION ALL
        SELECT article,progress,due,retained_id FROM retained_jobs
        ORDER BY due,retained_id,article LIMIT ?3
    )SQL");
    stmt.text(1, scope).real(2, now).integer(3, limit);
    std::vector<PublisherCommentJob> rows;
    while (stmt.step()) rows.push_back({stmt.col_text(0), stmt.col_text(1), stmt.col_int(3)});
    return rows;
}

long long State::retain_publisher_comment_page(const std::string& scope, const std::string& article,
                                           const std::string& progress, double due) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, R"SQL(
        INSERT INTO native_publisher_comment_retained(scope,article,due,progress)
        SELECT ?1,?2,?3,?4
        WHERE (SELECT count(*) FROM native_publisher_comment_pages WHERE scope=?1)
            + (SELECT count(*) FROM native_publisher_comment_retained WHERE scope=?1) < ?5
        RETURNING id
    )SQL");
    stmt.text(1, scope).text(2, article).real(3, due).text(4, progress).integer(5, publisher_frontier_limit);
    return stmt.step() ? stmt.col_int(0) : 0;
}

void State::save_publisher_comment_page(const std::string& scope, const std::string& article,
                                        const std::string& progress, double due, long long retained_id) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, retained_id
        ? "UPDATE native_publisher_comment_retained SET due=?,progress=? WHERE scope=? AND article=? AND id=?"
        : "UPDATE native_publisher_comment_pages SET due=?,progress=? WHERE scope=? AND article=?");
    stmt.real(1, due).text(2, progress).text(3, scope).text(4, article);
    if (retained_id) stmt.integer(5, retained_id);
    stmt.step();
}

void State::finish_publisher_comment_pages(const std::string& scope, const std::string& article, long long retained_id) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, retained_id
        ? "DELETE FROM native_publisher_comment_retained WHERE scope=? AND article=? AND id=?"
        : "DELETE FROM native_publisher_comment_pages WHERE scope=? AND article=?");
    stmt.text(1, scope).text(2, article);
    if (retained_id) stmt.integer(3, retained_id);
    stmt.step();
}

void State::queue_publisher_sitemaps(const std::string& watch, const std::string& site, long long pass,
                                     const std::vector<std::string>& urls) {
    if (urls.empty()) return;
    Stmt insert(db_, "INSERT INTO native_publisher_sitemaps(watch_id,site_id,url,pass) VALUES(?,?,?,?)"
                     " ON CONFLICT(watch_id,site_id,url) DO UPDATE SET pass=excluded.pass,pending=1,retry=0"
                     " WHERE pass<excluded.pass");
    for (const auto& url : urls) {
        insert.text(1, watch).text(2, site).text(3, url).integer(4, pass).step();
        insert.reset();
    }
    Stmt count(db_, "SELECT count(*) FROM native_publisher_sitemaps WHERE watch_id=? AND site_id=? AND pass=?");
    count.text(1, watch).text(2, site).integer(3, pass).step();
    if (count.col_int(0) > 2LL * publisher_frontier_limit) throw std::runtime_error("publisher sitemap pass exceeds capacity");
}

long long State::begin_publisher_sitemaps(const std::string& watch, const std::string& site,
                                          const std::vector<std::string>& roots) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    long long pass = 0;
    auto start = [&] {
        Stmt latest(db_, "SELECT coalesce(max(pass),0) FROM native_publisher_sitemaps WHERE watch_id=? AND site_id=?");
        latest.text(1, watch).text(2, site).step();
        pass = latest.col_int(0);
        if (next_publisher_sitemap(watch, site, pass)) return;
        if (roots.empty()) return;
        ++pass;
        Stmt retry(db_, "UPDATE native_publisher_sitemaps SET pass=?,pending=1,retry=0"
                        " WHERE watch_id=? AND site_id=? AND retry=1");
        retry.integer(1, pass).text(2, watch).text(3, site).step();
        queue_publisher_sitemaps(watch, site, pass, roots);
        Stmt prune(db_, "DELETE FROM native_publisher_sitemaps WHERE watch_id=? AND site_id=? AND pass<?");
        prune.text(1, watch).text(2, site).integer(3, pass - 1).step();
    };
    if (sqlite3_get_autocommit(db_)) transaction(start);
    else start();
    return pass;
}

std::optional<State::PublisherSitemap> State::next_publisher_sitemap(const std::string& watch, const std::string& site,
                                                                    long long pass) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT url,etag,last_modified,children,validator_binding FROM native_publisher_sitemaps"
                   " WHERE watch_id=? AND site_id=? AND pass=? AND pending=1 ORDER BY id LIMIT 1");
    stmt.text(1, watch).text(2, site).integer(3, pass);
    if (!stmt.step()) return std::nullopt;
    return PublisherSitemap{stmt.col_text(0), stmt.col_text(1), stmt.col_text(2), stmt.col_text(3), stmt.col_text(4)};
}

std::vector<std::string> State::pending_publisher_sitemaps(const std::string& watch, const std::string& site) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT url FROM native_publisher_sitemaps WHERE watch_id=? AND site_id=?"
                   " AND (pending=1 OR retry=1) ORDER BY id");
    stmt.text(1, watch).text(2, site);
    std::vector<std::string> urls;
    while (stmt.step()) urls.push_back(stmt.col_text(0));
    return urls;
}

void State::reconcile_publisher_scope(const std::string& watch, const std::string& site,
                                      const std::vector<std::string>& roots,
                                      const std::function<bool(const std::string&)>& sitemap_allowed,
                                      const std::function<bool(const std::string&)>& article_allowed) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    std::vector<std::string> excluded;
    {
        Stmt leads(db_, "SELECT url FROM native_publisher_leads WHERE watch_id=? AND site_id=?");
        leads.text(1, watch).text(2, site);
        while (leads.step()) {
            auto url = leads.col_text(0);
            if (!article_allowed(url)) excluded.push_back(std::move(url));
        }
    }
    for (const auto& url : excluded) finish_publisher_lead(watch, site, url);

    // Keep validators and cached edges. Unreachable maps can become eligible in a later revision.
    std::vector<std::string> visit;
    std::set<std::string> reachable;
    auto enqueue = [&](const std::string& url) {
        if (sitemap_allowed(url) && reachable.insert(url).second) visit.push_back(url);
    };
    for (const auto& root : roots) enqueue(root);
    Stmt map(db_, "SELECT children FROM native_publisher_sitemaps WHERE watch_id=? AND site_id=? AND url=?");
    while (!visit.empty()) {
        const auto url = std::move(visit.back());
        visit.pop_back();
        const bool found = map.text(1, watch).text(2, site).text(3, url).step();
        const auto cached = found ? map.col_text(0) : "";
        map.reset();
        if (cached.empty()) continue;
        const auto children = json::parse(cached);
        for (const auto& child : children.as_array()) enqueue(child.as_string());
    }
    Stmt retire(db_, "UPDATE native_publisher_sitemaps SET pending=0,retry=0"
                     " WHERE watch_id=? AND site_id=? AND url=? AND (pending=1 OR retry=1)");
    for (const auto& url : pending_publisher_sitemaps(watch, site)) {
        if (reachable.count(url)) continue;
        retire.text(1, watch).text(2, site).text(3, url).step();
        retire.reset();
    }
}

void State::refresh_discovery(const std::string& watch, const std::string& site, bool publisher) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    // A conditional response cannot expose links previously left out under another scope.
    const auto prefix = (publisher ? "publisher:" : "document:") + watch + ":" + site;
    Stmt pages(db_, "DELETE FROM pages WHERE url>=? AND url<?");
    pages.text(1, prefix + " ").text(2, prefix + "!").step();
    if (publisher) {
        Stmt maps(db_, "UPDATE native_publisher_sitemaps SET etag='',last_modified='',validator_binding=''"
                       " WHERE watch_id=? AND site_id=?");
        maps.text(1, watch).text(2, site).step();
    }
}

void State::refresh_publisher_extraction(const std::string& watch, const std::string& site) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    refresh_discovery(watch, site, true);
    // An origin's HTTP validators describe its bytes rather than our extraction rules.
    Stmt items(db_, "UPDATE items SET etag='',last_modified='' WHERE watch_id=? AND item_key>=? AND item_key<?"
                    " AND (etag<>'' OR last_modified<>'')");
    items.text(1, watch).text(2, site + ":").text(3, site + ";").step();
}

void State::set_item_validators(const std::string& watch, const std::string& key,
                                const std::string& etag, const std::string& last_modified) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE items SET etag=?,last_modified=? WHERE watch_id=? AND item_key=?");
    stmt.text(1, etag).text(2, last_modified).text(3, watch).text(4, key).step();
}

bool State::queue_naver_leads(const std::string& scope, const std::vector<std::pair<std::string, std::string>>& leads) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt count(db_, "SELECT count(*) FROM native_naver_leads WHERE scope=?");
    count.text(1, scope).step();
    auto room = 50'000 - count.col_int(0);
    Stmt insert(db_, "INSERT OR IGNORE INTO native_naver_leads(scope,key,payload) VALUES(?,?,?)");
    for (const auto& [key, payload] : leads) {
        if (room <= 0) return false;
        insert.text(1, scope).text(2, key).text(3, payload).step();
        room -= sqlite3_changes(db_);
        insert.reset();
    }
    return true;
}

std::vector<std::pair<std::string, std::string>> State::naver_leads(const std::string& scope, int limit) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt rows(db_, "SELECT key,payload FROM native_naver_leads WHERE scope=? ORDER BY attempts,id LIMIT ?");
    rows.text(1, scope).integer(2, limit);
    std::vector<std::pair<std::string, std::string>> pending;
    while (rows.step()) pending.emplace_back(rows.col_text(0), rows.col_text(1));
    return pending;
}

bool State::fail_naver_lead(const std::string& scope, const std::string& key, int max_attempts) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt update(db_, "UPDATE native_naver_leads SET attempts=attempts+1 WHERE scope=? AND key=? RETURNING attempts");
    update.text(1, scope).text(2, key);
    return update.step() && update.col_int(0) >= max_attempts;
}

void State::finish_naver_lead(const std::string& scope, const std::string& key) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt drop(db_, "DELETE FROM native_naver_leads WHERE scope=? AND key=?");
    drop.text(1, scope).text(2, key).step();
}

void State::watch_naver_blogs(const std::string& scope, const std::vector<std::string>& owners, int maximum, bool seed) {
    if (owners.empty()) return;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt count(db_, "SELECT count(*) FROM native_naver_blogs WHERE scope=?");
    count.text(1, scope).step();
    auto total = count.col_int(0);
    Stmt existing(db_, "UPDATE native_naver_blogs SET hits=hits+?,seed=max(seed,?) WHERE scope=? AND owner=?");
    Stmt add(db_, "INSERT INTO native_naver_blogs(scope,owner,seed) VALUES(?,?,?)");
    for (const auto& owner : owners) {
        existing.integer(1, seed ? 0 : 1).integer(2, seed).text(3, scope).text(4, owner).step();
        const bool known = sqlite3_changes(db_) != 0;
        existing.reset();
        if (!known && (seed || total < maximum)) {
            add.text(1, scope).text(2, owner).integer(3, seed).step();
            add.reset();
            ++total;
        }
    }
}

std::vector<std::string> State::due_naver_blogs(const std::string& scope, double now, int limit) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt rows(db_, "SELECT owner FROM native_naver_blogs WHERE scope=? AND due<=? AND active=1"
                   " ORDER BY seed DESC,hits DESC,due,owner LIMIT ?");
    rows.text(1, scope).real(2, now).integer(3, limit);
    std::vector<std::string> due;
    while (rows.step()) due.push_back(rows.col_text(0));
    return due;
}

void State::poll_naver_blog(const std::string& scope, const std::string& owner, double due, bool active) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt update(db_, "UPDATE native_naver_blogs SET due=?,active=? WHERE scope=? AND owner=?");
    update.real(1, due).integer(2, active).text(3, scope).text(4, owner).step();
}

void State::restore_naver_lead(const std::string& scope, const std::string& key, const std::string& payload, int attempts) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt insert(db_, "INSERT INTO native_naver_leads(scope,key,payload,attempts) VALUES(?,?,?,?)");
    insert.text(1, scope).text(2, key).text(3, payload).integer(4, attempts).step();
}

void State::restore_naver_blog(const std::string& scope, const std::string& owner, double due, int hits, bool seed, bool active) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt insert(db_, "INSERT INTO native_naver_blogs(scope,owner,due,hits,seed,active) VALUES(?,?,?,?,?,?)");
    insert.text(1, scope).text(2, owner).real(3, due).integer(4, hits).integer(5, seed).integer(6, active).step();
}

void State::queue_naver_thread(const std::string& scope, const std::string& article, double due, const std::string& payload) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt insert(db_, "INSERT OR IGNORE INTO native_naver_threads(scope,article,due,payload) VALUES(?,?,?,?)");
    insert.text(1, scope).text(2, article).real(3, due).text(4, payload).step();
}

std::vector<std::pair<double, std::string>> State::due_naver_threads(const std::string& scope, double now, int limit) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt rows(db_, "SELECT due,article FROM native_naver_threads WHERE scope=? AND due>=0 AND due<=? ORDER BY due,article LIMIT ?");
    rows.text(1, scope).real(2, now).integer(3, limit);
    std::vector<std::pair<double, std::string>> due;
    while (rows.step()) due.emplace_back(rows.col_real(0), rows.col_text(1));
    return due;
}

std::string State::naver_thread(const std::string& scope, const std::string& article) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt row(db_, "SELECT payload FROM native_naver_threads WHERE scope=? AND article=?");
    row.text(1, scope).text(2, article);
    if (!row.step()) throw std::runtime_error("missing Naver comment visit");
    return row.col_text(0);
}

void State::save_naver_thread(const std::string& scope, const std::string& article, double due, const std::string& payload) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt update(db_, "UPDATE native_naver_threads SET due=?,payload=? WHERE scope=? AND article=?");
    update.real(1, due).text(2, payload).text(3, scope).text(4, article).step();
}

void State::finish_naver_thread(const std::string& scope, const std::string& article) {
    save_naver_thread(scope, article, -1, "{}");
}

std::vector<std::pair<std::string, std::string>> State::naver_comment_candidates(const std::string& watch,
    const std::string& kind, double since, int limit) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Stmt rows(db_, "SELECT i.item_id,i.url FROM items AS i"
                   " LEFT JOIN native_naver_threads AS t ON t.scope=? AND t.article=i.item_id"
                   " LEFT JOIN native_control AS ack ON ack.kind=? AND ack.id=i.item_key"
                   " WHERE i.watch_id=? AND i.first_seen>=? AND i.item_key>='naver:' AND i.item_key<'naver;'"
                   " AND i.item_key>=? AND i.item_key<? AND t.article IS NULL"
                   " AND (?=0 OR json_extract(ack.value,'$.full_text')=1)"
                   " ORDER BY i.first_seen DESC,i.item_key DESC LIMIT ?");
    const auto prefix = "naver:" + kind;
    rows.text(1, watch + ":" + kind).text(2, "naver_delivery:" + watch).text(3, watch).real(4, since)
        .text(5, prefix + ":").text(6, prefix + ";").integer(7, kind == "cafe").integer(8, limit);
    std::vector<std::pair<std::string, std::string>> articles;
    while (rows.step()) articles.emplace_back(rows.col_text(0), rows.col_text(1));
    return articles;
}

void State::retry_publisher_sitemap(const std::string& watch, const std::string& site, const std::string& url) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE native_publisher_sitemaps SET pending=0,retry=1 WHERE watch_id=? AND site_id=? AND url=?");
    stmt.text(1, watch).text(2, site).text(3, url).step();
}

void State::finish_publisher_sitemap(const std::string& watch, const std::string& site, long long pass,
                                     const PublisherSitemap& map, const std::vector<std::string>& children,
                                     const std::vector<PublisherLead>& articles) {
    transaction([&] {
        queue_publisher_sitemaps(watch, site, pass, children);
        Stmt stmt(db_, "UPDATE native_publisher_sitemaps SET pending=0,retry=0,etag=?,last_modified=?,children=?,validator_binding=?"
                       " WHERE watch_id=? AND site_id=? AND url=? AND pass=?");
        stmt.text(1, map.etag).text(2, map.last_modified).text(3, map.children).text(4, map.validator_binding)
            .text(5, watch).text(6, site).text(7, map.url).integer(8, pass).step();
        if (!queue_publisher_leads(watch, site, articles) ||
            (articles.empty() && !children.empty() && publisher_pending(watch, site) > publisher_frontier_limit))
            throw std::runtime_error("publisher discovery frontier exceeds capacity");
    });
}

void State::queue_youtube_visit(const std::string& scope, const std::string& video, double due, const std::string& payload) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "INSERT INTO native_youtube_visits(scope,video,due,payload) VALUES(?,?,?,?)"
                   " ON CONFLICT(scope,video) DO NOTHING");
    stmt.text(1, scope).text(2, video).real(3, due).text(4, payload).step();
}

std::vector<std::pair<double, std::string>> State::due_youtube_visits(const std::string& scope, double now, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT due,video FROM native_youtube_visits WHERE scope=? AND due >= 0 AND due <= ? ORDER BY due,video LIMIT ?");
    stmt.text(1, scope).real(2, now).integer(3, limit);
    std::vector<std::pair<double, std::string>> result;
    while (stmt.step()) result.emplace_back(stmt.col_real(0), stmt.col_text(1));
    return result;
}

std::string State::youtube_visit(const std::string& scope, const std::string& video) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT payload FROM native_youtube_visits WHERE scope=? AND video=?");
    stmt.text(1, scope).text(2, video);
    if (!stmt.step()) throw std::runtime_error("state: missing YouTube visit");
    return stmt.col_text(0);
}

std::vector<State::YoutubeVisit> State::youtube_visits(const std::string& scope) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT video,payload,due FROM native_youtube_visits WHERE scope=? ORDER BY video");
    stmt.text(1, scope);
    std::vector<YoutubeVisit> visits;
    while (stmt.step()) visits.push_back({stmt.col_text(0), stmt.col_text(1), stmt.col_real(2)});
    return visits;
}

void State::save_youtube_visit(const std::string& scope, const std::string& video, double due, const std::string& payload) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE native_youtube_visits SET due=?,payload=? WHERE scope=? AND video=?");
    stmt.real(1, due).text(2, payload).text(3, scope).text(4, video).step();
}

YoutubeVideoWork State::queue_youtube_video(const std::string& scope, const std::string& video,
                                             const std::string& signature, double due) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt queue(db_, "INSERT INTO native_youtube_videos(scope,video,signature,due) VALUES(?,?,?,?)"
                     " ON CONFLICT(scope,video) DO UPDATE SET signature=excluded.signature,"
                     " due=CASE WHEN native_youtube_videos.signature='' THEN native_youtube_videos.due ELSE excluded.due END"
                     " WHERE native_youtube_videos.signature<>excluded.signature");
    queue.text(1, scope).text(2, video).text(3, signature).real(4, due).step();
    return youtube_video(scope, video).value();
}

std::optional<YoutubeVideoWork> State::youtube_video(const std::string& scope, const std::string& video) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt read(db_, "SELECT due,enriched FROM native_youtube_videos WHERE scope=? AND video=?");
    if (!read.text(1, scope).text(2, video).step()) return std::nullopt;
    return YoutubeVideoWork{read.col_real(0), read.col_int(1) != 0};
}

void State::import_youtube_video(const std::string& scope, const std::string& video, double due, bool enriched) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "INSERT INTO native_youtube_videos(scope,video,signature,due,enriched) VALUES(?,?,'',?,?)");
    stmt.text(1, scope).text(2, video).real(3, due).integer(4, enriched).step();
}

bool State::has_youtube_work(const std::string& video_scope, const std::string& comment_scope) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT 1 FROM native_youtube_videos WHERE scope=? UNION ALL"
                   " SELECT 1 FROM native_youtube_visits WHERE scope=? LIMIT 1");
    return stmt.text(1, video_scope).text(2, comment_scope).step();
}

std::vector<std::string> State::due_youtube_videos(const std::string& scope, double now, int limit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT video FROM native_youtube_videos WHERE scope=? AND due>=0 AND due<=? ORDER BY due,video LIMIT ?");
    stmt.text(1, scope).real(2, now).integer(3, limit);
    std::vector<std::string> result;
    while (stmt.step()) result.push_back(stmt.col_text(0));
    return result;
}

void State::finish_youtube_video(const std::string& scope, const std::string& video, bool enriched) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE native_youtube_videos SET due=-1,enriched=max(enriched,?) WHERE scope=? AND video=?");
    stmt.integer(1, enriched).text(2, scope).text(3, video).step();
}

void State::transaction(const std::function<void()>& operation, bool commit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    // A grouped import retains the usual per-item rollback boundary.
    if (!sqlite3_get_autocommit(db_)) {
        exec("SAVEPOINT ghn_nested");
        try {
            operation();
            if (!commit) exec("ROLLBACK TO ghn_nested");
            exec("RELEASE ghn_nested");
        } catch (...) {
            if (!sqlite3_get_autocommit(db_) &&
                sqlite3_exec(db_, "ROLLBACK TO ghn_nested; RELEASE ghn_nested", nullptr, nullptr, nullptr) != SQLITE_OK) {
                sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
                throw DatabaseError("state savepoint rollback failed");
            }
            throw;
        }
        return;
    }
    exec("BEGIN IMMEDIATE");
    try {
        operation();
        exec(commit ? "COMMIT" : "ROLLBACK");
    } catch (...) {
        if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void State::stage_delivery(const std::string& destination, const std::string& source,
                           const std::string& items, long long count, const std::string& raw_sha,
                           const std::string& raw_type, const std::string& raw_body, bool private_mission,
                           const std::string& publication_pin) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    const auto packed = outbox::encode(items);
    bool inline_body = false;
    if (!raw_sha.empty()) {
        Stmt shared(db_, "SELECT 1 FROM native_outbox_raw WHERE sha=?");
        if (!shared.text(1, raw_sha).step()) {
            // Most small private responses have one owner and leave in the next batch.
            // Promote an inline response when a second reservation needs the same bytes.
            Stmt prior(db_, "SELECT raw_body FROM native_outbox WHERE raw_sha=? AND raw_sha<>'' LIMIT 1");
            const bool repeat = prior.text(1, raw_sha).step();
            inline_body = !repeat && packed && private_mission && count == 1 && raw_body.size() <= 256;
            if (!inline_body) {
                if (repeat && prior.col_blob(0) != raw_body)
                    throw DatabaseError("pending originals disagree");
                prior.reset();
                Stmt body(db_, "INSERT INTO native_outbox_raw(sha,body) VALUES(?,?)");
                body.text(1, raw_sha).blob(2, raw_body).step();
                if (repeat) {
                    Stmt move(db_, "UPDATE native_outbox SET raw_body=X'' WHERE raw_sha=? AND raw_sha<>''");
                    move.text(1, raw_sha).step();
                }
            }
        }
    }
    Stmt stmt(db_, "INSERT INTO native_outbox(destination,source,items,item_total,raw_sha,raw_type,raw_body,private_mission,publication_pin)"
                   " VALUES(?,?,?,?,?,?,?,?,?)");
    stmt.text(1, destination).text(2, source);
    if (packed) stmt.blob(3, *packed);
    else stmt.text(3, items);
    static const std::string empty;
    stmt.integer(4, count).text(5, raw_sha).text(6, raw_type).blob(7, inline_body ? raw_body : empty)
        .integer(8, private_mission).text(9, publication_pin).step();
}

std::optional<State::ArchiveDelivery> State::archive_delivery(const std::string& watch) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT run_id,spool_root,receipt,complete FROM archive_delivery_runs WHERE watch_id=?");
    if (!stmt.text(1, watch).step()) return std::nullopt;
    return ArchiveDelivery{stmt.col_text(0), stmt.col_text(1), stmt.col_text(2), stmt.col_int(3) != 0};
}

void State::start_archive_delivery(const std::string& watch, const std::string& run, const std::string& spool_root,
                                   const std::string& receipt) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "INSERT INTO archive_delivery_runs(watch_id,run_id,spool_root,receipt) VALUES(?,?,?,?)");
    stmt.text(1, watch).text(2, run).text(3, spool_root).text(4, receipt).step();
}

void State::stage_archive_item(const std::string& watch, const std::string& run, const std::string& payload) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "INSERT INTO archive_delivery_items(watch_id,run_id,payload) VALUES(?,?,?)");
    stmt.text(1, watch).text(2, run).text(3, payload).step();
}

void State::each_archive_item(const std::string& watch, const std::string& run,
                              const std::function<void(long long, const std::string&)>& visit) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT id,payload FROM archive_delivery_items WHERE watch_id=? AND run_id=? ORDER BY id");
    stmt.text(1, watch).text(2, run);
    while (stmt.step()) visit(stmt.col_int(0), stmt.col_text(1));
}

void State::drop_archive_item(long long id) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "DELETE FROM archive_delivery_items WHERE id=?");
    stmt.integer(1, id).step();
}

void State::complete_archive_delivery(const std::string& watch, const std::string& run, const std::string& receipt,
                                      bool complete) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE archive_delivery_runs SET receipt=?,complete=? WHERE watch_id=? AND run_id=?");
    stmt.text(1, receipt).integer(2, complete).text(3, watch).text(4, run).step();
}

void State::settle_archive_delivery(const std::string& watch, const std::string& run) {
    transaction([&] {
        for (const char* sql : {"DELETE FROM archive_delivery_items WHERE watch_id=? AND run_id=?",
                                "DELETE FROM archive_delivery_runs WHERE watch_id=? AND run_id=?"}) {
            Stmt stmt(db_, sql);
            stmt.text(1, watch).text(2, run).step();
        }
    });
}

std::vector<PendingDelivery> State::pending_deliveries(const std::string& destination, const std::string& source,
                                                       int max_items) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    // Count shared and legacy bodies toward the existing batch limit without loading their bytes.
    Stmt stmt(db_, "SELECT q.id,ghimera_rows(q.items),q.raw_sha,q.raw_type,coalesce(nullif(length(r.body),0),length(q.raw_body)),"
                   " q.item_offset,q.attempt_count,q.attempt_at,q.publication_pin,q.item_total"
                   " FROM native_outbox q LEFT JOIN native_outbox_raw r ON r.sha=q.raw_sha"
                   " WHERE q.destination=? AND q.source=? ORDER BY q.id LIMIT 256");
    stmt.text(1, destination).text(2, source);
    std::vector<PendingDelivery> result;
    std::set<std::string> bodies;
    size_t size = 0;
    while (stmt.step()) {
        auto sha = stmt.col_text(2);
        if (!sha.empty() && bodies.insert(sha).second) size += static_cast<size_t>(stmt.col_int(4));
        PendingDelivery next{stmt.col_int(0), stmt.col_text(1), std::move(sha), stmt.col_text(3),
                             static_cast<int>(stmt.col_int(5)), static_cast<int>(stmt.col_int(6)), stmt.col_real(7), stmt.col_text(8)};
        size += next.items.size();
        if (size > 16 * 1024 * 1024 && !result.empty() && !next.count) break;
        result.push_back(std::move(next));
        // Do not decompress later groups for this batch. Legacy rows with no
        // count retain the byte bound. Never split an existing reservation.
        if (max_items > 0 && !result.front().count) {
            const auto total = stmt.col_int(9);
            const auto offset = result.back().offset;
            if (total >= static_cast<long long>(offset) + max_items) break;
            if (total > offset) max_items -= static_cast<int>(total - offset);
        }
    }
    return result;
}

bool State::has_pending_delivery(const std::string& destination, const std::string& source) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT 1 FROM native_outbox WHERE destination=? AND source=? LIMIT 1");
    return stmt.text(1, destination).text(2, source).step();
}

bool State::has_column(const std::string& table, const std::string& name) {
    Stmt column(db_, "SELECT 1 FROM pragma_table_info(?) WHERE name=?");
    return column.text(1, table).text(2, name).step();
}

bool State::has_pending_standing_delivery(const std::string& source) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    // Older state has no recorded output scope and must retain the existing pending-delivery check.
    Stmt stmt(db_, has_column("native_outbox", "private_mission")
        ? "SELECT 1 FROM native_outbox WHERE source=? AND private_mission=0 LIMIT 1"
        : "SELECT 1 FROM native_outbox WHERE source=? LIMIT 1");
    return stmt.text(1, source).step();
}

std::string State::delivery_raw_body(const PendingDelivery& delivery) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT r.body,q.raw_body FROM native_outbox q LEFT JOIN native_outbox_raw r ON r.sha=q.raw_sha"
                   " WHERE q.id=? AND q.raw_sha=?");
    if (!stmt.integer(1, delivery.id).text(2, delivery.raw_sha).step())
        throw std::runtime_error("pending original response no longer exists");
    auto body = stmt.col_blob(0);
    if (body.empty()) return stmt.col_blob(1);  // small private and legacy inline originals
    return body;
}

void State::move_unreserved_youtube_comments(const std::string& from, const std::string& to) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    // Do not disturb the membership or key of a batch that may already have reached the store.
    // Decode once. Only a non-empty array made entirely of comments can move.
    Stmt stmt(db_, "UPDATE native_outbox SET destination=? WHERE destination=? AND source=? AND attempt_count=0"
                   " AND (SELECT min(item.key)=0 AND min(json_extract(item.value,'$.collected_via') IS 'comments')"
                   " FROM json_each(ghimera_rows(native_outbox.items)) AS item)");
    stmt.text(1, to).text(2, from).text(3, compat::records::video).step();
}

long long State::pending_delivery_items(const std::string& destination, const std::string& source) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT coalesce(sum(coalesce(item_total,json_array_length(ghimera_rows(items)))-item_offset),0)"
                   " FROM native_outbox WHERE destination=? AND source=?");
    stmt.text(1, destination).text(2, source);
    return stmt.step() ? stmt.col_int(0) : 0;
}

WorkloadCounts State::workload_counts() {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    WorkloadCounts result;
    Stmt runs(db_, "SELECT count(*) FILTER (WHERE json_extract(r.value,'$.state')='queued'),"
                   " count(*) FILTER (WHERE json_extract(r.value,'$.state')='running'),"
                   " count(*) FILTER (WHERE json_extract(r.value,'$.state')='queued'"
                   " AND json_extract(c.value,'$.mode')='standing' AND coalesce(json_extract(c.value,'$.max_items'),0)=0)"
                   " FROM native_control AS c INDEXED BY native_control_pending"
                   " JOIN native_control AS r ON r.kind='runs:'||c.id AND r.id=json_extract(c.value,'$.active_run')"
                   " WHERE c.kind='collections' AND json_type(c.value,'$.active_run')='text'");
    if (runs.step()) {
        result.queued = runs.col_int(0);
        result.running = runs.col_int(1);
        result.queued_watches = runs.col_int(2);
    }
    Stmt outbox(db_, "SELECT count(*), coalesce(sum(coalesce(item_total,json_array_length(ghimera_rows(items)))-item_offset),0),"
                     " count(*) FILTER (WHERE attempt_count>0) FROM native_outbox");
    if (outbox.step()) {
        result.delivery_entries = outbox.col_int(0);
        result.delivery_items = outbox.col_int(1);
        result.delivery_reservations = outbox.col_int(2);
    }
    return result;
}

std::vector<MissionCount> State::mission_counts() {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt rows(db_, "SELECT json_extract(value,'$.state'),coalesce(json_extract(value,'$.recovery_hold'),''),count(*),"
                   "coalesce(sum(json_extract(value,'$.recovery_attempts')),0) FROM native_control"
                   " WHERE kind='collections' AND json_extract(value,'$.mode')='mission' GROUP BY 1,2");
    std::vector<MissionCount> counts;
    while (rows.step()) counts.push_back({rows.col_text(0), rows.col_text(1), rows.col_int(2), rows.col_int(3)});
    return counts;
}

bool State::has_pending_watch(const std::string& source, const std::string& watch, const std::string& site,
                              const std::string& item_id) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "SELECT 1 FROM native_outbox AS pending, json_each(ghimera_rows(pending.items)) AS item"
                   " WHERE pending.source=? AND item.key>=pending.item_offset"
                   " AND json_extract(item.value,'$.watch.watch_id')=?"
                   " AND (?3='' OR json_extract(item.value,'$.watch.site_id')=?3)"
                   " AND (?4='' OR json_extract(item.value,'$.item_id')=?4) LIMIT 1");
    return stmt.text(1, source).text(2, watch).text(3, site).text(4, item_id).step();
}

void State::prepare_delivery(long long id, int count, double now) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    Stmt stmt(db_, "UPDATE native_outbox SET attempt_count=?,attempt_at=? WHERE id=? AND attempt_count=0");
    stmt.integer(1, count).real(2, now).integer(3, id).step();
    if (sqlite3_changes(db_) != 1) throw std::runtime_error("delivery attempt already prepared");
}

void State::settle_delivery(const PendingDelivery& delivery, int total) {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    int next = delivery.offset + delivery.count;
    if (next == total) {
        Stmt stmt(db_, "DELETE FROM native_outbox WHERE id=? AND item_offset=? AND attempt_count=?");
        stmt.integer(1, delivery.id).integer(2, delivery.offset).integer(3, delivery.count).step();
    } else {
        Stmt stmt(db_, "UPDATE native_outbox SET item_offset=?,attempt_count=0,attempt_at=0"
                       " WHERE id=? AND item_offset=? AND attempt_count=?");
        stmt.integer(1, next).integer(2, delivery.id).integer(3, delivery.offset).integer(4, delivery.count).step();
    }
    if (sqlite3_changes(db_) != 1) throw std::runtime_error("delivery attempt changed");
    if (next == total && !delivery.raw_sha.empty()) {
        Stmt clean(db_, "DELETE FROM native_outbox_raw WHERE sha=?"
                        " AND NOT EXISTS (SELECT 1 FROM native_outbox WHERE raw_sha=? AND raw_sha<>'')");
        clean.text(1, delivery.raw_sha).text(2, delivery.raw_sha).step();
    }

}

int State::written_on(const std::string& source, const std::string& collector, const std::string& day) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT written FROM native_daily WHERE source=? AND collector=? AND day=?");
    s.text(1, source).text(2, collector).text(3, day);
    return s.step() ? static_cast<int>(s.col_int(0)) : 0;
}

long long State::total_written(const std::string& source, const std::string& collector) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT COALESCE(SUM(written),0) FROM native_daily WHERE source=? AND collector=?");
    return s.text(1, source).text(2, collector).step() ? s.col_int(0) : 0;
}

void State::add_written(const std::string& source, const std::string& collector, const std::string& day, int n) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO native_daily (source, collector, day, written) VALUES (?,?,?,?)"
                " ON CONFLICT (source, collector, day) DO UPDATE SET written=native_daily.written + excluded.written");
    s.text(1, source).text(2, collector).text(3, day).integer(4, n);
    s.step();
}

}  // namespace ghn
