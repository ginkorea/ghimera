#include "compat/posts.hpp"
#include "compat/layout.hpp"
#include "owner_post_import.hpp"

#include <climits>
#include <cmath>
#include <filesystem>
#include <fcntl.h>
#include <linux/fs.h>
#include <memory>
#include <sqlite3.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "owner_post.hpp"
#include "rx.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

void need(bool condition, const char* message) {
    if (!condition) throw std::invalid_argument(message);
}

class Rows {
public:
    Rows(sqlite3* db, const std::string& query) : row_(prepare(db, query.c_str()), sqlite3_finalize) {}
    bool next() {
        const auto status = sqlite3_step(row_.get());
        need(status == SQLITE_ROW || status == SQLITE_DONE, "owner-post SQLite snapshot read failed");
        return status == SQLITE_ROW;
    }
    std::string text(int column) const {
        need(sqlite3_column_type(row_.get(), column) == SQLITE_TEXT, "owner-post SQLite snapshot expects text");
        const auto* chars = sqlite3_column_text(row_.get(), column);
        return {reinterpret_cast<const char*>(chars), static_cast<size_t>(sqlite3_column_bytes(row_.get(), column))};
    }
    int64_t integer(int column) const {
        need(sqlite3_column_type(row_.get(), column) == SQLITE_INTEGER,
             "owner-post SQLite snapshot expects an integer");
        return sqlite3_column_int64(row_.get(), column);
    }
    double number(int column) const {
        const auto kind = sqlite3_column_type(row_.get(), column);
        need(kind == SQLITE_FLOAT || kind == SQLITE_INTEGER, "owner-post SQLite snapshot expects a number");
        return sqlite3_column_double(row_.get(), column);
    }
    bool present(int column) const { return sqlite3_column_type(row_.get(), column) != SQLITE_NULL; }
    void bind(int parameter, const std::string& value) {
        need(sqlite3_bind_text(row_.get(), parameter, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) ==
                 SQLITE_OK,
             "owner-post SQLite text binding failed");
    }
    void bind(int parameter, int64_t value) {
        need(sqlite3_bind_int64(row_.get(), parameter, value) == SQLITE_OK, "owner-post SQLite integer binding failed");
    }
    void apply() {
        need(!next(), "owner-post SQLite write returned a row");
        reset();
    }
    void reset() { need(sqlite3_reset(row_.get()) == SQLITE_OK, "owner-post SQLite statement reset failed"); }

private:
    static sqlite3_stmt* prepare(sqlite3* db, const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        need(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK,
             "owner-post SQLite snapshot schema is incomplete");
        return stmt;
    }
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> row_;
};

using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

Database open_database(const std::string& path, int mode) {
    sqlite3* raw = nullptr;
    const auto status = sqlite3_open_v2(path.c_str(), &raw, mode, nullptr);
    Database db(raw, sqlite3_close);
    need(status == SQLITE_OK, "owner-post SQLite snapshot cannot be opened");
    return db;
}

std::string file_digest(const std::string& path) {
    File file(std::fopen(path.c_str(), "rb"), std::fclose);
    need(file != nullptr, "owner-post snapshot file cannot be opened");
    return sha256_file(file.get(), std::filesystem::file_size(path));
}

std::string snapshot_digest(const Spec& spec, const std::string& database, const std::string& writer) {
    const auto wal = database + "-wal";
    need(!std::filesystem::exists(wal) || std::filesystem::file_size(wal) == 0,
         "owner-post needs a SQLite backup with its WAL data checkpointed");
    return sha256_hex(spec.digest + "\n" + sha256_hex(writer) + "\n" + file_digest(database));
}

std::string read_only_uri(const std::string& path) {
    std::string uri = "file:";
    static constexpr char hex[] = "0123456789ABCDEF";
    for (const unsigned char c : std::filesystem::absolute(path).string()) {
        if (c == '/' || c == '.' || c == '_' || c == '-' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z'))
            uri += static_cast<char>(c);
        else {
            uri += '%';
            uri += hex[c >> 4];
            uri += hex[c & 15];
        }
    }
    return uri + "?mode=ro";
}

class RollbackDirectory {
public:
    explicit RollbackDirectory(const std::filesystem::path& output) {
        path = (output.parent_path() / ".owner-post-rollback-XXXXXX").string();
        need(::mkdtemp(path.data()) != nullptr, "cannot create a private owner-post rollback directory");
    }
    RollbackDirectory(const RollbackDirectory&) = delete;
    RollbackDirectory& operator=(const RollbackDirectory&) = delete;
    ~RollbackDirectory() {
        if (!path.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    }
    void publish(const std::string& output) {
        need(::syscall(SYS_renameat2, AT_FDCWD, path.c_str(), AT_FDCWD, output.c_str(), RENAME_NOREPLACE) == 0,
             "cannot publish owner-post rollback directory without replacing an existing destination");
        path.clear();
    }
    std::string path;
};

double day_start(const std::string& day) {
    auto stamp = parse_instant(day + "T00:00:00Z");
    need(stamp && utc_day(*stamp) == day, "owner-post snapshot contains an invalid UTC day");
    return *stamp;
}

std::pair<std::string, OwnerPostLead> incumbent_key(const std::string& key) {
    static const Regex syntax(R"(\A(blog|cafe|news):([A-Za-z0-9_-]{1,40})/([0-9]{1,15})\z)");
    const auto match = syntax.search(key);
    need(match.has_value(), "owner-post snapshot contains an invalid lead identity");
    OwnerPostLead lead;
    lead.owner = match->group(2);
    lead.post = match->group(3);
    return {match->group(1), lead};
}

}  // namespace

json::Value import_owner_post_state(const Spec& spec, const std::string& database, const std::string& writer,
                                    State* state, double now) {
    std::map<std::string, const OwnerPostRecipe*> routes;
    for (const auto& site : spec.sites)
        if (site.owner_post) routes.emplace(site.owner_post->kind, &*site.owner_post);
    need(spec.output().extension == RecordExtension::owner_posts && !routes.empty(),
         "state transfer requires an owner-post recipe");
    const auto snapshot = json::parse(writer);
    need(snapshot.str("schema") == format_name("external-collector-state/1"),
         "invalid owner-post writer checkpoint schema");
    const auto day = snapshot.str("day");
    day_start(day);
    const auto written = snapshot.integer("written_today", -1);
    need(written >= 0 && written <= INT_MAX, "invalid owner-post UTC delivery allowance");
    const auto fingerprint = snapshot_digest(spec, database, writer);
    auto db = open_database(database, SQLITE_OPEN_READONLY);

    auto receipt = json::Value::object();
    const auto scope_for = [&](const std::string& kind) { return spec.watch_id + ":" + kind; };
    const auto expiry = [&](const std::string& kind, const std::string& saved) {
        return owner_post_seen_until(day_start(saved), routes.at(kind)->seen_retention_days);
    };
    const auto apply = [&] {
        if (state) {
            if (const auto previous = state->control_get(compat::posts::import_kind, spec.watch_id)) {
                receipt = json::parse(*previous);
                need(receipt.str("snapshot_sha256") == fingerprint,
                     "a different owner-post snapshot is already imported");
                receipt.set("replayed", true);
                return;
            }
            need(!state->has_items(spec.watch_id) && !state->has_pending_watch(compat::posts::field, spec.watch_id),
                 "owner-post import requires an unused standing watch");
        }
        long long suppressed = 0, pending = 0, blogs = 0, cafes = 0;
        Rows seen(db.get(), "SELECT key,day FROM seen ORDER BY key");
        while (seen.next()) {
            const auto key = seen.text(0);
            const auto [kind, lead] = incumbent_key(key);
            if (!routes.count(kind)) continue;
            const auto until = expiry(kind, seen.text(1));
            if (until <= now) continue;
            if (state) state->control_set(compat::posts::seen_by_scope + scope_for(kind), key, std::to_string(until));
            ++suppressed;
        }
        Rows leads(db.get(), "SELECT key,lead,day,attempts FROM pending WHERE key NOT IN (SELECT key FROM seen) ORDER "
                             "BY day,attempts,key");
        while (leads.next()) {
            const auto key = leads.text(0);
            auto [kind, lead] = incumbent_key(key);
            if (!routes.count(kind) || expiry(kind, leads.text(2)) <= now) continue;
            const auto& recipe = *routes.at(kind);
            const auto payload = json::parse(leads.text(1));
            lead.route = payload.str("route");
            lead.query = payload.str("query");
            lead.title = payload.str("title");
            lead.snippet = payload.str("snippet");
            lead.published = payload.str("published");
            const auto club = payload.integer("club_id");
            lead.club = club > 0 ? std::to_string(club) : "";
            if (kind == "cafe") {
                const Regex link(recipe.lead_pattern);
                if (const auto match = link.search(payload.str("url"));
                    match && ascii_lower(match->named("owner").value_or("")) == lead.owner &&
                    match->named("post") == lead.post)
                    lead.owner = match->named("owner").value_or(lead.owner);
            }
            const auto attempts = leads.integer(3);
            need(payload.str("key") == key && payload.str("kind") == kind && lead.key(recipe) == key &&
                     owner_post_lead(lead.saved()).has_value() && attempts >= 0 && attempts < INT_MAX,
                 "owner-post snapshot contains an invalid pending lead");
            if (state) {
                auto saved = lead.saved();
                saved.set("queued_day", leads.text(2));
                state->restore_owner_post_lead(scope_for(kind), key, json::dump(saved), static_cast<int>(attempts));
            }
            ++pending;
        }
        if (routes.count("blog")) {
            static const Regex owner(R"(\A[a-zA-Z0-9_-]{3,40}\z)");
            Rows watch(db.get(), "SELECT blog_id,origin,hits,polled,active FROM watch ORDER BY blog_id");
            while (watch.next()) {
                const auto id = watch.text(0);
                const auto hits = watch.integer(2);
                const auto polled = watch.number(3);
                const auto active = watch.integer(4);
                need(owner.search(id).has_value() && hits >= 0 && hits <= INT_MAX && std::isfinite(polled) &&
                         polled >= 0 && (active == 0 || active == 1),
                     "owner-post snapshot contains an invalid blog watch");
                const auto due = polled ? polled + routes.at("blog")->rss_refresh_seconds : 0;
                if (state)
                    state->restore_post_owner(scope_for("blog"), id, due, static_cast<int>(hits),
                                              watch.text(1) == "seed", active == 1);
                ++blogs;
            }
        }
        if (routes.count("cafe")) {
            static const Regex owner(R"(\A[a-z0-9_]{2,40}\z)");
            Rows cache(db.get(), "SELECT cafe_url,club_id FROM cafes ORDER BY cafe_url");
            while (cache.next()) {
                const auto slug = cache.text(0);
                const auto club = cache.integer(1);
                need(owner.search(slug).has_value() && club > 0 && club <= INT_MAX,
                     "owner-post snapshot contains an invalid Café ID");
                if (state)
                    state->control_set(compat::posts::group_cache + scope_for("cafe"), slug, std::to_string(club));
                ++cafes;
            }
        }
        const auto spent = day == utc_day(now) ? written : 0;
        receipt.set("schema", compat::posts::import_receipt);
        receipt.set("watch_id", spec.watch_id);
        receipt.set("snapshot_sha256", fingerprint);
        receipt.set("seen", static_cast<int64_t>(suppressed));
        receipt.set("pending", static_cast<int64_t>(pending));
        receipt.set("blogs", static_cast<int64_t>(blogs));
        receipt.set("cafes", static_cast<int64_t>(cafes));
        receipt.set("written_today", spent);
        if (state) {
            if (spent) state->add_written(compat::posts::field, "ghimera-native", day, static_cast<int>(spent));
            state->control_set(compat::posts::import_kind, spec.watch_id, json::dump(receipt));
        }
    };
    if (state)
        state->transaction(apply);
    else
        apply();
    return receipt;
}

json::Value export_owner_post_state(const Spec& spec, const std::string& database, const std::string& writer,
                                    State& state, const std::string& state_directory, const std::string& output,
                                    double now) {
    const auto imported = state.control_get(compat::posts::import_kind, spec.watch_id);
    need(imported && json::parse(*imported).str("snapshot_sha256") == snapshot_digest(spec, database, writer),
         "owner-post rollback requires the original import inputs");
    need(!state.has_pending_watch(compat::posts::field, spec.watch_id),
         "settle the owner-post outbox before exporting rollback state");
    const auto today = utc_day(now);
    auto old_writer = json::parse(writer);
    const auto spent = (old_writer.str("day") == today ? old_writer.integer("written_today") : 0) +
                       state.written_on(compat::posts::field, owner_post_delivery_counter(spec.watch_id), today);
    need(spent >= 0 && spent <= INT_MAX, "owner-post rollback UTC delivery allowance exceeds capacity");

    RollbackDirectory staging(output);
    const auto collector_path = staging.path + "/collector.sqlite";
    need(create_exclusive(collector_path, std::string{}, 0600), "cannot create owner-post rollback database");
    long long delivered = 0, comments = 0, pending = 0, blogs = 0, cafes = 0;
    {
        auto source = open_database(database, SQLITE_OPEN_READONLY);
        auto db = open_database(collector_path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI);
        auto* copy = sqlite3_backup_init(db.get(), "main", source.get(), "main");
        need(copy != nullptr, "cannot start copying the original owner-post database");
        const auto copied = sqlite3_backup_step(copy, -1);
        const auto finished = sqlite3_backup_finish(copy);
        need(copied == SQLITE_DONE && finished == SQLITE_OK, "cannot copy the original owner-post database");
        {
            Rows mode(db.get(), "PRAGMA journal_mode=DELETE");
            need(mode.next() && mode.text(0) == "delete",
                 "owner-post rollback database needs a standalone journal mode");
        }
        Rows attach(db.get(), "ATTACH DATABASE ? AS native");
        attach.bind(1, read_only_uri(state_directory + "/watch-state.sqlite3"));
        attach.apply();
        need(sqlite3_db_readonly(db.get(), "native") == 1, "owner-post native state must be attached read-only");
        Rows(db.get(), "BEGIN").apply();

        Rows mark(
            db.get(),
            "INSERT INTO seen(key,day) VALUES (?,?) ON CONFLICT(key) DO UPDATE SET day=max(seen.day,excluded.day)");
        Rows items(db.get(), "SELECT i.item_key,i.item_id,i.version,c.value FROM native.items i"
                             " LEFT JOIN native.native_control c ON c.id=i.item_key AND c.kind=? WHERE i.watch_id=? "
                             "ORDER BY i.item_key");
        items.bind(1, compat::posts::delivery_by_watch + spec.watch_id);
        items.bind(2, spec.watch_id);
        while (items.next()) {
            const auto key = items.text(0);
            need((starts_with(key, compat::posts::item_key) || starts_with(key, compat::posts::comment_key)) &&
                     items.present(3),
                 "owner-post acquisition is missing an acknowledged delivery checkpoint");
            const auto proof = json::parse(items.text(3));
            const auto version = proof.integer("version");
            need(version > 0 && proof.str("key") == key && proof.str("id") == items.text(1) &&
                     version == items.integer(2) && proof.str("watch") == spec.watch_id,
                 "owner-post delivery checkpoint does not match acquisition state");
            const auto day = proof.str("day");
            day_start(day);
            if (starts_with(key, compat::posts::comment_key)) {
                need(key == compat::posts::comment_key + items.text(1),
                     "owner-post comment checkpoint identity is inconsistent");
                comments += version;
            } else {
                const auto legacy_key = key.substr(sizeof(compat::posts::item_key) - 1);
                incumbent_key(legacy_key);
                mark.bind(1, legacy_key);
                mark.bind(2, day);
                mark.apply();
            }
            delivered += version;
        }
        need(delivered == state.total_written(compat::posts::field, owner_post_delivery_counter(spec.watch_id)),
             "owner-post delivery count does not match the acknowledged checkpoints");
        Rows written(db.get(),
                     "INSERT INTO counters(day,name,host,value)"
                     " SELECT day,'items_written','',written FROM native.native_daily WHERE source=? AND collector=?"
                     " ON CONFLICT(day,name,host) DO UPDATE SET value=counters.value+excluded.value");
        written.bind(1, compat::posts::field);
        written.bind(2, owner_post_delivery_counter(spec.watch_id));
        written.apply();
        Rows remove_pending(db.get(), "DELETE FROM pending WHERE key>=? AND key<?");
        Rows pending_insert(db.get(), "INSERT INTO pending(key,lead,day,attempts) VALUES (?,?,?,?)");
        Rows original_day(source.get(), "SELECT day FROM pending WHERE key=?");
        Rows remove_terminal(db.get(), "DELETE FROM pending WHERE key IN"
                                       " (SELECT key FROM seen WHERE key>=? AND key<? AND day>=?)");
        for (const auto& site : spec.sites) {
            if (!site.owner_post) continue;
            const auto& route = *site.owner_post;
            const auto scope = spec.watch_id + ":" + route.kind;
            {
                Rows suppressions(db.get(), "SELECT id,value FROM native.native_control WHERE kind=? ORDER BY id");
                suppressions.bind(1, compat::posts::seen_by_scope + scope);
                while (suppressions.next()) {
                    const auto key = suppressions.text(0);
                    need(incumbent_key(key).first == route.kind, "invalid owner-post suppression scope");
                    const auto expiry = std::stod(suppressions.text(1));
                    need(std::isfinite(expiry), "invalid owner-post suppression date");
                    if (expiry <= now) continue;
                    mark.bind(1, key);
                    mark.bind(2, utc_day(expiry - (route.seen_retention_days + 1) * 86400.0));
                    mark.apply();
                }
            }
            remove_pending.bind(1, route.kind + ":");
            remove_pending.bind(2, route.kind + ";");
            remove_pending.apply();
            Rows queue(db.get(), std::string("SELECT key,payload,attempts FROM native.") + compat::layout::leads +
                                     " WHERE scope=? ORDER BY id");
            queue.bind(1, scope);
            while (queue.next()) {
                const auto key = queue.text(0);
                const auto payload = json::parse(queue.text(1));
                const auto lead = owner_post_lead(payload);
                const auto attempts = queue.integer(2);
                need(lead && lead->key(route) == key && attempts >= 0, "invalid native owner-post pending lead");
                auto queued_day = payload.str("queued_day");
                if (queued_day.empty()) {
                    original_day.bind(1, key);
                    queued_day = original_day.next() ? original_day.text(0) : today;
                    original_day.reset();
                }
                if (owner_post_seen_until(day_start(queued_day), route.seen_retention_days) <= now) continue;
                auto legacy = json::Value::object();
                legacy.set("kind", route.kind);
                legacy.set("key", key);
                legacy.set("url", owner_post_url(route.public_url, *lead));
                legacy.set("via", lead->route == "search" ? "keyword" : "watchlist");
                legacy.set("route", lead->route);
                legacy.set("query", lead->query);
                legacy.set("title", lead->title);
                legacy.set("snippet", lead->snippet);
                legacy.set("published", lead->published);
                legacy.set("club_id", lead->club.empty() ? json::Value{}
                                                         : json::Value(static_cast<int64_t>(std::stoll(lead->club))));
                pending_insert.bind(1, key);
                pending_insert.bind(2, json::dump(legacy));
                pending_insert.bind(3, queued_day);
                pending_insert.bind(4, attempts);
                pending_insert.apply();
                ++pending;
            }
            // A pending lead can outlive an expired entry in the original seen table.
            remove_terminal.bind(1, route.kind + ":");
            remove_terminal.bind(2, route.kind + ";");
            remove_terminal.bind(3, utc_day(now - route.seen_retention_days * 86400.0));
            remove_terminal.apply();
            pending -= sqlite3_changes64(db.get());
            if (route.kind == "blog") {
                Rows update(
                    db.get(),
                    std::string(
                        "INSERT INTO watch(blog_id,origin,added,hits,polled,active)"
                        " SELECT owner,CASE seed WHEN 1 THEN 'seed' ELSE 'link' END,?1,hits,max(0,due-?2),active"
                        " FROM native.") +
                        compat::layout::owners +
                        " WHERE scope=?3"
                        " ON CONFLICT(blog_id) DO UPDATE SET origin=CASE excluded.origin WHEN 'seed' THEN 'seed' ELSE "
                        "watch.origin END,"
                        " hits=excluded.hits,polled=excluded.polled,active=excluded.active");
                update.bind(1, today);
                update.bind(2, route.rss_refresh_seconds);
                update.bind(3, scope);
                update.apply();
                blogs = sqlite3_changes64(db.get());
            } else if (route.kind == "cafe") {
                Rows update(db.get(), "INSERT INTO cafes(cafe_url,club_id) SELECT id,CAST(value AS INTEGER)"
                                      " FROM native.native_control WHERE kind=? ON CONFLICT(cafe_url) DO UPDATE SET "
                                      "club_id=excluded.club_id");
                update.bind(1, compat::posts::group_cache + scope);
                update.apply();
                cafes = sqlite3_changes64(db.get());
            }
        }
        Rows(db.get(), "COMMIT").apply();
    }
    old_writer.set("day", today);
    old_writer.set("written_today", static_cast<int64_t>(spent));
    const auto writer_bytes = json::dump(old_writer) + "\n";
    need(create_exclusive(staging.path + "/writer.json", writer_bytes, 0600),
         "cannot create owner-post rollback writer checkpoint");
    auto receipt = json::Value::object();
    receipt.set("schema", compat::posts::export_receipt);
    receipt.set("watch_id", spec.watch_id);
    receipt.set("acknowledged", static_cast<int64_t>(delivered));
    receipt.set("comments_acknowledged", static_cast<int64_t>(comments));
    receipt.set("pending", static_cast<int64_t>(pending));
    receipt.set("blogs", static_cast<int64_t>(blogs));
    receipt.set("cafes", static_cast<int64_t>(cafes));
    receipt.set("written_today", static_cast<int64_t>(spent));
    auto files = json::Value::object();
    files.set("collector.sqlite", file_digest(collector_path));
    files.set("writer.json", sha256_hex(writer_bytes));
    receipt.set("files", std::move(files));
    need(create_exclusive(staging.path + "/receipt.json", json::dump(receipt) + "\n", 0600),
         "cannot create owner-post rollback receipt");
    staging.publish(output);
    return receipt;
}

}  // namespace ghn
