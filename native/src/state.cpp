#include "state.hpp"

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <stdexcept>

#include "util.hpp"

namespace ghn {

namespace {

const char* kSchema = R"SQL(
CREATE TABLE IF NOT EXISTS items (
    watch_id TEXT NOT NULL, item_key TEXT NOT NULL, item_id TEXT NOT NULL, url TEXT NOT NULL,
    etag TEXT NOT NULL DEFAULT '', last_modified TEXT NOT NULL DEFAULT '',
    content_sha256 TEXT NOT NULL, version INTEGER NOT NULL,
    first_seen REAL NOT NULL, last_seen REAL NOT NULL, last_changed REAL NOT NULL,
    revisits INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (watch_id, item_key));
CREATE TABLE IF NOT EXISTS pages (
    url TEXT PRIMARY KEY, etag TEXT NOT NULL DEFAULT '', last_modified TEXT NOT NULL DEFAULT '',
    body_sha256 TEXT NOT NULL DEFAULT '', checked_at REAL NOT NULL);
CREATE TABLE IF NOT EXISTS requests (host TEXT NOT NULL, at REAL NOT NULL);
CREATE INDEX IF NOT EXISTS requests_host_at ON requests (host, at);
CREATE TABLE IF NOT EXISTS hosts (
    host TEXT PRIMARY KEY, cooldown_until REAL NOT NULL DEFAULT 0,
    blocked_reason TEXT NOT NULL DEFAULT '', blocked_status INTEGER NOT NULL DEFAULT 0,
    blocked_at REAL NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS cursors (
    watch_id TEXT NOT NULL, site_id TEXT NOT NULL, next_url TEXT NOT NULL,
    PRIMARY KEY (watch_id, site_id));
CREATE TABLE IF NOT EXISTS native_conversations (
    watch_id TEXT NOT NULL, item_key TEXT NOT NULL, post_count INTEGER NOT NULL,
    last_version INTEGER NOT NULL, first_seen REAL NOT NULL, closed INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (watch_id, item_key));
CREATE TABLE IF NOT EXISTS native_posts (
    conversation_id TEXT NOT NULL, post_key TEXT NOT NULL, item_id TEXT NOT NULL,
    content_sha256 TEXT NOT NULL, version INTEGER NOT NULL, first_seen REAL NOT NULL,
    n INTEGER NOT NULL DEFAULT 0, payload TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (conversation_id, post_key));
CREATE TABLE IF NOT EXISTS native_daily (
    source TEXT NOT NULL, collector TEXT NOT NULL, day TEXT NOT NULL, written INTEGER NOT NULL,
    PRIMARY KEY (source, collector, day));
)SQL";

class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("state: ") + sqlite3_errmsg(db));
    }
    ~Stmt() { sqlite3_finalize(s_); }
    Stmt& text(int i, const std::string& v) { sqlite3_bind_text(s_, i, v.c_str(), static_cast<int>(v.size()), SQLITE_TRANSIENT); return *this; }
    Stmt& real(int i, double v) { sqlite3_bind_double(s_, i, v); return *this; }
    Stmt& integer(int i, long long v) { sqlite3_bind_int64(s_, i, v); return *this; }
    bool step() {
        int rc = sqlite3_step(s_);
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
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

State::State(const std::string& directory, bool create) {
    struct stat st;
    if (create && ::lstat(directory.c_str(), &st) != 0) make_dirs(directory, 0700);
    if (::lstat(directory.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode))
        throw std::runtime_error("watch state " + directory + " is not a real directory");
    if ((st.st_mode & 077) || st.st_uid != ::getuid())
        throw std::runtime_error("watch state " + directory + " must be owned by this user and mode 0700");
    std::string path = directory + "/watch-state.sqlite3";
    struct stat fst;
    bool fresh = ::lstat(path.c_str(), &fst) != 0;
    if (!fresh && S_ISLNK(fst.st_mode)) throw std::runtime_error("watch state file is a symlink");
    if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) !=
        SQLITE_OK)
        throw std::runtime_error("cannot open watch state " + path);
    if (fresh) ::chmod(path.c_str(), 0600);
    sqlite3_busy_timeout(db_, 5000);
    exec("PRAGMA journal_mode=WAL");
    exec(kSchema);
}

State::~State() {
    if (db_) sqlite3_close(db_);
}

void State::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "error";
        sqlite3_free(err);
        throw std::runtime_error("state: " + msg);
    }
}

std::optional<SeenItem> State::item(const std::string& watch_id, const std::string& key) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT item_id, url, etag, last_modified, content_sha256, version, first_seen, last_seen, revisits"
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
    return it;
}

std::set<std::string> State::known_keys(const std::string& watch_id, const std::vector<std::string>& keys) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::set<std::string> known;
    for (const auto& k : keys) {
        Stmt one(db_, "SELECT 1 FROM items WHERE watch_id=? AND item_key=?");
        one.text(1, watch_id).text(2, k);
        if (one.step()) known.insert(k);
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
                                             const std::vector<int>& ages, double now, int limit) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    std::vector<std::string> due;
    if (ages.empty()) return due;
    Stmt s(db_, "SELECT url, first_seen, revisits FROM items WHERE watch_id=? AND item_key >= ? AND item_key < ?"
                " AND revisits < ? ORDER BY first_seen");
    s.text(1, watch_id).text(2, site_id + ":").text(3, site_id + ";").integer(4, static_cast<long long>(ages.size()));
    while (s.step()) {
        double first = s.col_real(1);
        long long done = s.col_int(2);
        if (done >= 0 && static_cast<size_t>(done) < ages.size() && now - first >= ages[static_cast<size_t>(done)])
            due.push_back(s.col_text(0));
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
    Stmt s(db_, "SELECT etag, last_modified, body_sha256 FROM pages WHERE url=?");
    s.text(1, url);
    if (!s.step()) return std::nullopt;
    return PageValidators{s.col_text(0), s.col_text(1), s.col_text(2)};
}

void State::save_page(const std::string& url, const std::string& etag, const std::string& last_modified,
                      const std::string& body_sha256, double now) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO pages (url, etag, last_modified, body_sha256, checked_at) VALUES (?,?,?,?,?)"
                " ON CONFLICT (url) DO UPDATE SET etag=excluded.etag, last_modified=excluded.last_modified,"
                " body_sha256=excluded.body_sha256, checked_at=excluded.checked_at");
    s.text(1, url).text(2, etag).text(3, last_modified).text(4, body_sha256).real(5, now);
    s.step();
}

void State::record_request(const std::string& host, double now) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt a(db_, "INSERT INTO requests (host, at) VALUES (?, ?)");
    a.text(1, host).real(2, now);
    a.step();
    Stmt b(db_, "DELETE FROM requests WHERE at < ?");
    b.real(1, now - 7200.0);
    b.step();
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

void State::unblock(const std::string& host) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "UPDATE hosts SET blocked_reason='', blocked_status=0 WHERE host=?");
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

int State::written_on(const std::string& source, const std::string& collector, const std::string& day) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "SELECT written FROM native_daily WHERE source=? AND collector=? AND day=?");
    s.text(1, source).text(2, collector).text(3, day);
    return s.step() ? static_cast<int>(s.col_int(0)) : 0;
}

void State::add_written(const std::string& source, const std::string& collector, const std::string& day, int n) {
    std::lock_guard<std::recursive_mutex> g(mu_);
    Stmt s(db_, "INSERT INTO native_daily (source, collector, day, written) VALUES (?,?,?,?)"
                " ON CONFLICT (source, collector, day) DO UPDATE SET written=native_daily.written + excluded.written");
    s.text(1, source).text(2, collector).text(3, day).integer(4, n);
    s.step();
}

}  // namespace ghn
