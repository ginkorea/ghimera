#include "publication_queue.hpp"
#include "publication_catalog.hpp"

#include <sqlite3.h>
#include <algorithm>
#include <array>

#include "private_store.hpp"
#include "record_json.hpp"
#include "state.hpp"

namespace ghn::publication {
using ai::fields;
using json::Value;

namespace {
constexpr std::array outages{"recipient_unavailable", "readback_failed", "store_failed"};

// Keep large immutable manifests off the hot receipt pages. The stream alias
// is never silently rebound, even after all its deliveries were acknowledged.
constexpr char schema[] = R"SQL(
CREATE TABLE IF NOT EXISTS publication_identity (
    singleton INTEGER PRIMARY KEY CHECK(singleton=1), installation TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS publication_stream (
    destination TEXT PRIMARY KEY, binding TEXT NOT NULL, producer TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS publication_manifest (
    delivery TEXT PRIMARY KEY, wire TEXT NOT NULL, digest TEXT NOT NULL) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS publication_queue (
    delivery TEXT PRIMARY KEY, destination TEXT NOT NULL, sequence INTEGER NOT NULL,
    source TEXT NOT NULL, mode TEXT NOT NULL, subject TEXT NOT NULL, approval TEXT NOT NULL,
    bytes INTEGER NOT NULL, created REAL NOT NULL,
    status TEXT NOT NULL DEFAULT 'queued' CHECK(status IN ('queued','sending','published','verified','uncertain','held')),
    attempts INTEGER NOT NULL DEFAULT 0, retry_at REAL NOT NULL DEFAULT 0, reason TEXT NOT NULL DEFAULT '',
    published_at REAL NOT NULL DEFAULT 0, verified_at REAL NOT NULL DEFAULT 0, UNIQUE(destination,sequence));
CREATE TABLE IF NOT EXISTS publication_copy (
    delivery TEXT PRIMARY KEY, sha256 TEXT NOT NULL,
    status TEXT NOT NULL DEFAULT 'resident' CHECK(status IN ('resident','removing','removed')),
    changed REAL NOT NULL DEFAULT 0) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS publication_shared ON publication_copy(sha256);
CREATE INDEX IF NOT EXISTS publication_open ON publication_queue(retry_at,created) WHERE status <> 'verified';
CREATE INDEX IF NOT EXISTS publication_latest ON publication_queue(verified_at);
)SQL";

void changed(sqlite3* db) {
    require(sqlite3_changes(db) == 1, "receipt_conflict");
}
}  // namespace

void Backlog::add(const std::string& destination, long long size, long long count) {
    deliveries += count;
    bytes += size;
    auto& target = destinations[destination];
    target.deliveries += count;
    target.bytes += size;
}

bool QueueSize::full(QueueSize limit, long long extra_bytes, long long in_flight) const {
    return deliveries + in_flight >= limit.deliveries || bytes >= limit.bytes || extra_bytes > limit.bytes - bytes;
}

QueueSize Backlog::usage(const std::string& destination) const {
    if (destination.empty()) return {deliveries, bytes};
    const auto it = destinations.find(destination);
    return it == destinations.end() ? QueueSize{} : it->second;
}

bool Backlog::full(const Limits& limits, const std::string& destination, long long extra) const {
    if (usage().full({limits.deliveries, limits.bytes}, extra)) return true;
    const auto cap = limits.destinations.find(destination);
    return cap != limits.destinations.end() && usage(destination).full(cap->second, extra);
}

bool Backlog::near_capacity(const Limits& limits, long long in_flight) const {
    if (usage().full({limits.deliveries, limits.bytes}, 0, in_flight)) return true;
    for (const auto& [id, limit] : limits.destinations)
        if (usage(id).full(limit, 0, in_flight)) return true;
    return false;
}

void Ledger::install(const Policy& p) {
    state_.transaction([&] {
        if (!installed()) {
            // Provision before first approval only. A missing queue later is a recovery event.
            require(!std::filesystem::exists(p.state / ".ghimera-grants"), "missing_queue");
            state_.exec(schema);
            Sql(state_.db_, "INSERT INTO publication_identity VALUES(1,?)").text(p.installation()).run();
        }
        if (!state_.has_column("publication_copy", "delivery")) state_.exec(schema);
        if (p.archive) Catalog(state_).install();
        check(p);
    });
}

void Ledger::check(const Policy& p) const {
    std::lock_guard lock(state_.mu_);
    Sql row(state_.db_, "SELECT installation FROM publication_identity WHERE singleton=1");
    require(row.step() && row.bytes(0) == p.installation(), "queue_volume_mismatch");
    if (p.archive)
        require(Catalog(state_).installed() && state_.has_column("publication_archive_issue", "boundary"),
                "archive_prepare_required");
}

bool Ledger::installed() const {
    std::lock_guard lock(state_.mu_);
    return state_.has_column("publication_queue", "verified_at");
}

bool Ledger::full(const Limits& limits, const std::string& destination, long long extra) const {
    return pending(limits).full(limits, destination, extra);
}

Backlog Ledger::pending(const Limits& limits) const {
    std::lock_guard lock(state_.mu_);
    if (limits.destinations.empty()) {
        Sql rows(state_.db_,
                 "SELECT count(*),coalesce(sum(bytes),0) FROM publication_queue WHERE status <> 'verified'");
        require(rows.step(), "missing_queue");
        return {rows.number(0), rows.number(1), {}};
    }
    Sql rows(state_.db_, "SELECT destination,count(*),sum(bytes) FROM publication_queue INDEXED BY publication_open"
                         " WHERE status <> 'verified' GROUP BY destination");
    Backlog backlog;
    while (rows.step())
        backlog.add(rows.bytes(0), rows.number(2), rows.number(1));
    return backlog;
}

std::string Ledger::enqueue(Manifest m, const Policy& p) {
    auto grant = p.select(m.mode, m.source, m.subject, m.revision);
    require(grant && grant->approval.sha256 == m.approval.sha256 && grant->destination == m.destination &&
                p.producer == m.producer && grant->installation_sha256 == m.installation_sha256,
            "approval_changed");
    const auto id = m.id();
    const auto binding = p.destinations.at(m.destination).fingerprint();
    auto db = state_.db_;
    state_.transaction([&] {
        Sql(db, "INSERT OR IGNORE INTO publication_stream VALUES(?,?,?)")
            .text(m.destination)
            .text(binding)
            .text(m.producer)
            .run();
        Sql stream(db, "SELECT binding,producer FROM publication_stream WHERE destination=?");
        require(stream.text(m.destination).step() && stream.bytes(0) == binding && stream.bytes(1) == m.producer,
                "stream_binding_changed");
        Sql existing(db, "SELECT 1 FROM publication_queue WHERE delivery=?");
        if (existing.text(id).step()) {
            require(ticket(id).manifest.id() == id, "receipt_conflict");
            return;
        }
        Sql last(db, "SELECT delivery FROM publication_queue WHERE destination=? ORDER BY sequence DESC LIMIT 1");
        m.sequence = 1;
        m.previous_manifest_sha256.clear();
        if (last.text(m.destination).step()) {
            const auto prior = ticket(last.bytes(0));
            require(prior.manifest.sequence < INT64_MAX && prior.manifest.installation_sha256 == m.installation_sha256,
                    "stream_binding_changed");
            m.sequence = prior.manifest.sequence + 1;
            m.previous_manifest_sha256 = sha256_hex(prior.wire);
        }
        auto wire = m.bytes();
        auto bytes = m.transferred() + static_cast<long long>(wire.size());
        require(bytes <= p.limits.capacity(m.destination).bytes, "delivery_too_large");
        require(!full(p.limits, m.destination, bytes), "publication_backpressure");
        Sql(db, "INSERT INTO publication_manifest VALUES(?,?,?)").text(id).text(wire).text(sha256_hex(wire)).run();
        Sql(db,
            "INSERT INTO publication_queue(delivery,destination,sequence,source,mode,subject,approval,bytes,created)"
            " VALUES(?,?,?,?,?,?,?,?,?)")
            .text(id)
            .text(m.destination)
            .integer(m.sequence)
            .text(m.source)
            .text(m.mode)
            .text(m.subject)
            .text(m.approval.sha256)
            .integer(bytes)
            .real(now_seconds())
            .run();
        const auto& body = m.objects.front();
        if (body.role == "result" || body.role == "metadata")
            Sql(db, "INSERT INTO publication_copy(delivery,sha256) VALUES(?,?)").text(id).text(body.sha256).run();
    });
    return id;
}

// The first unsettled entry stops the verifiable prefix even when later
// receipts have arrived. One read snapshot spans all destination lookups.
Value Ledger::checkpoints() const {
    std::lock_guard lock(state_.mu_);
    auto db = state_.db_;
    Sql streams(db, R"SQL(SELECT s.producer,s.destination,
        coalesce((SELECT max(sequence) FROM publication_queue WHERE destination=s.destination),0),
        (SELECT min(sequence) FROM publication_queue INDEXED BY publication_open
         WHERE status <> 'verified' AND destination=s.destination)
        FROM publication_stream s ORDER BY s.destination)SQL");
    auto out = Value::object();
    while (streams.step()) {
        const auto producer = streams.bytes(0), destination = streams.bytes(1);
        const auto last = streams.number(2);
        const auto through = streams.null(3) ? last : streams.number(3) - 1;
        require(identifier(producer) && identifier(destination) && through >= 0 && through <= last,
                "invalid_checkpoint");
        std::string head;
        if (through) {
            Sql row(db, "SELECT m.digest FROM publication_queue q JOIN publication_manifest m USING(delivery)"
                        " WHERE q.destination=? AND q.sequence=? AND q.status='verified' AND q.verified_at>0");
            require(row.text(destination).integer(through).step(), "missing_checkpoint");
            head = row.bytes(0);
            require(digest(head), "invalid_checkpoint");
        }
        out.set(sha256_hex(producer + "/" + destination),
                fields({{"admitted", last}, {"through", through}, {"last_manifest_sha256", head}}));
    }
    return out;
}

Value Ledger::status(const Limits& limits) const {
    std::lock_guard lock(state_.mu_);
    auto db = state_.db_;
    // Keep the aggregate cursor open through the queue queries. Moving a pinned
    // row into the publisher is atomic and must be visible on one side of this snapshot.
    Sql staged(db, "SELECT count(*),sum(coalesce(q.item_total,json_array_length(ghimera_rows(q.items)))-q.item_offset),"
                   " sum(length(cast(q.items AS blob))+coalesce(length(r.body),length(q.raw_body))),"
                   " count(*) FILTER (WHERE q.attempt_count>0),min(nullif(q.attempt_at,0))"
                   " FROM native_outbox q LEFT JOIN native_outbox_raw r ON r.sha=q.raw_sha"
                   " WHERE q.publication_pin<>''");
    require(staged.step(), "missing_outbox");
    auto info = fields({{"max_pending", limits.deliveries}, {"max_bytes", limits.bytes}});
    auto local = fields({{"entries", staged.number(0)},
                         {"records", staged.number(1)},
                         {"payload_bytes", staged.number(2)},
                         {"reserved", staged.number(3)}});
    if (!staged.null(4)) local.set("oldest_attempt_at", staged.real_at(4));
    if (staged.number(0)) local.set("action", "inspect_collector_receipts");
    info.set("staged_outbox", std::move(local));
    auto categories = Value::object();
    Sql counts(db, "SELECT status,count(*),sum(bytes),min(created),min(nullif(retry_at,0)),destination"
                   " FROM publication_queue INDEXED BY publication_open WHERE status <> 'verified'"
                   " GROUP BY status,destination");
    Backlog backlog;
    double retry = 0, now = now_seconds(), oldest = now;
    while (counts.step()) {
        const auto name = counts.bytes(0);
        categories.set(name, categories.integer(name) + counts.number(1));
        backlog.add(counts.bytes(5), counts.number(2), counts.number(1));
        oldest = std::min(oldest, counts.real_at(3));
        if (!counts.null(4)) retry = retry ? std::min(retry, counts.real_at(4)) : counts.real_at(4);
    }
    info.set("pending", backlog.deliveries);
    info.set("queues_empty", backlog.deliveries == 0 && staged.number(0) == 0);
    info.set("pending_bytes", backlog.bytes);
    info.set("pressure", backlog.full(limits));
    if (!limits.destinations.empty()) {
        auto targets = Value::object();
        for (const auto& [id, limit] : limits.destinations) {
            const auto usage = backlog.usage(id);
            targets.set(id, fields({{"max_pending", limit.deliveries},
                                    {"max_bytes", limit.bytes},
                                    {"pending", usage.deliveries},
                                    {"pending_bytes", usage.bytes},
                                    {"pressure", backlog.full(limits, id)}}));
        }
        info.set("by_destination", std::move(targets));
    }
    info.set("oldest_seconds", now - oldest);
    info.set("retry_at", retry);
    info.set("states", std::move(categories));
    Sql last(
        db, "SELECT delivery,verified_at FROM publication_queue WHERE verified_at>0 ORDER BY verified_at DESC LIMIT 1");
    if (last.step()) info.set("last_verified", fields({{"delivery_id", last.bytes(0)}, {"at", last.real_at(1)}}));
    auto unresolved = Value::array();
    Sql rows(db, "SELECT delivery,destination,sequence,source,mode,status,reason,attempts,retry_at"
                 " FROM publication_queue WHERE status <> 'verified' ORDER BY created LIMIT 32");
    while (rows.step()) {
        unresolved.push(fields({{"delivery_id", rows.bytes(0)},
                                {"destination", rows.bytes(1)},
                                {"sequence", rows.number(2)},
                                {"source", rows.bytes(3)},
                                {"mode", rows.bytes(4)},
                                {"status", rows.bytes(5)},
                                {"reason", rows.bytes(6)},
                                {"attempts", rows.number(7)},
                                {"retry_at", rows.real_at(8)},
                                {"action", rows.bytes(5) == "held" ? "inspect_and_reconcile" : "automatic_retry"}}));
    }
    info.set("oldest", std::move(unresolved));
    if (Catalog catalog(state_); catalog.installed()) info.set("archive", catalog.status());
    return info;
}

bool Ledger::pauses_destination(const std::string& reason) {
    return std::ranges::find(outages, reason) != outages.end();
}

std::vector<std::string> Ledger::due(int limit) const {
    std::lock_guard lock(state_.mu_);
    require(limit >= 1 && limit <= 1024, "invalid_limit");
    Sql rows(state_.db_, "SELECT delivery FROM publication_queue WHERE status <> 'verified'"
                         " AND status <> 'held' AND retry_at<=?1"
                         " AND destination NOT IN (SELECT destination FROM publication_queue"
                         " WHERE status <> 'verified' AND retry_at>?1 AND reason IN (?3,?4,?5))"
                         " ORDER BY created,sequence LIMIT ?2");
    rows.real(now_seconds()).integer(limit);
    for (const auto* reason : outages)
        rows.text(reason);
    std::vector<std::string> ids;
    while (rows.step())
        ids.push_back(rows.bytes(0));
    return ids;
}

Ticket Ledger::ticket(const std::string& id) const {
    std::lock_guard lock(state_.mu_);
    require(digest(id), "invalid_delivery");
    Sql row(state_.db_, "SELECT m.wire,m.digest,q.status,q.attempts,q.verified_at,q.sequence,q.destination,"
                        "q.source,q.mode,q.subject,q.approval,q.bytes,q.published_at FROM publication_queue q"
                        " JOIN publication_manifest m ON m.delivery=q.delivery WHERE q.delivery=?");
    require(row.text(id).step(), "missing_delivery");
    Ticket t;
    t.id = id;
    t.wire = row.bytes(0);
    require(sha256_hex(t.wire) == row.bytes(1), "manifest_mismatch");
    t.manifest = Manifest::parse(t.wire);
    const auto& m = t.manifest;
    require(m.id() == id && m.sequence == row.number(5) && m.destination == row.bytes(6) && m.source == row.bytes(7) &&
                m.mode == row.bytes(8) && m.subject == row.bytes(9) && m.approval.sha256 == row.bytes(10) &&
                row.number(11) == m.transferred() + static_cast<long long>(t.wire.size()),
            "receipt_conflict");
    t.status = row.bytes(2);
    t.attempts = row.number(3);
    t.verified_at = row.real_at(4);
    t.published_at = row.real_at(12);
    return t;
}

bool Ledger::legacy_watch() const {
    std::lock_guard lock(state_.mu_);
    if (state_.has_column("native_control", "value")) return false;
    require(!state_.has_column("native_outbox", "items") && !installed() &&
                state_.has_column("items", "content_sha256") && state_.has_column("pages", "body_sha256") &&
                state_.has_column("cursors", "next_url") && state_.has_column("hosts", "blocked_reason"),
            "invalid_watch_state");
    return true;
}

std::map<std::string, long long> Ledger::pending_runs() const {
    std::lock_guard lock(state_.mu_);
    std::map<std::string, long long> counts;
    if (state_.has_column("archive_delivery_runs", "receipt")) {
        Sql rows(state_.db_, "SELECT coalesce(json_extract(receipt,'$.record_source'),'unknown'),count(*) FROM "
                             "archive_delivery_runs GROUP BY 1");
        while (rows.step())
            counts[rows.bytes(0)] += rows.number(1);
    }
    return counts;
}

std::map<std::string, long long> Ledger::local_queues() const {
    std::lock_guard lock(state_.mu_);
    std::map<std::string, long long> counts;
    if (state_.has_column("native_outbox", "items")) {
        Sql rows(
            state_.db_,
            "SELECT source,sum(json_array_length(ghimera_rows(items))-item_offset) FROM native_outbox GROUP BY source");
        while (rows.step())
            counts[rows.bytes(0)] += rows.number(1);
    }
    if (state_.has_column("archive_delivery_items", "payload")) {
        Sql rows(state_.db_, "SELECT coalesce(json_extract(payload,'$.record_source'),'unknown'),count(*) FROM "
                             "archive_delivery_items GROUP BY 1");
        while (rows.step())
            counts[rows.bytes(0)] += rows.number(1);
    }
    return counts;
}

bool Ledger::open_feed(const std::string& source) const {
    std::lock_guard lock(state_.mu_);
    if (!installed()) return false;
    Sql row(state_.db_, "SELECT 1 FROM publication_queue WHERE status <> 'verified' AND source=? AND mode IN "
                        "('standing','request') LIMIT 1");
    return row.text(source).step();
}

void Ledger::each(const std::function<void(const Ticket&)>& visit, const std::string& source) const {
    if (!installed()) return;
    // Finish the SQLite statement before starting any potentially slow readback.
    long long cursor = 0, last = 0;
    {
        std::lock_guard lock(state_.mu_);
        Sql row(state_.db_, "SELECT coalesce(max(rowid),0) FROM publication_queue");
        require(row.step(), "missing_queue");
        last = row.number(0);
    }
    while (cursor < last) {
        std::vector<std::string> ids;
        {
            std::lock_guard lock(state_.mu_);
            Sql rows(state_.db_, "SELECT rowid,delivery FROM publication_queue WHERE rowid>? AND rowid<=? AND (?='' OR "
                                 "source=?) ORDER BY rowid LIMIT 128");
            rows.integer(cursor).integer(last).text(source).text(source);
            while (rows.step()) {
                cursor = rows.number(0);
                ids.push_back(rows.bytes(1));
            }
        }
        if (ids.empty()) break;
        for (const auto& id : ids)
            visit(ticket(id));
    }
}

std::vector<Copy> Ledger::copies(const std::string& destination, long long after, long long count) const {
    std::lock_guard lock(state_.mu_);
    std::vector<Copy> result;
    Sql rows(state_.db_, R"SQL(SELECT q.delivery, q.sequence, coalesce(c.status, 'original'),coalesce(c.sha256,''),
             EXISTS(SELECT 1 FROM publication_copy x WHERE x.sha256=c.sha256 AND x.delivery!=c.delivery)
             FROM publication_queue q LEFT JOIN publication_copy c ON c.delivery=q.delivery
             WHERE q.destination=? AND q.sequence>? ORDER BY q.sequence LIMIT ?)SQL");
    rows.text(destination).integer(after).integer(count);
    while (rows.step())
        result.push_back({rows.bytes(0), rows.bytes(2), rows.bytes(3), rows.number(1), rows.number(4) != 0});
    return result;
}

void Ledger::mark_copy(const std::string& id, bool complete) {
    std::lock_guard lock(state_.mu_);
    Sql(state_.db_, "UPDATE publication_copy SET status=?,changed=? WHERE delivery=? AND status=? "
                    "AND EXISTS(SELECT 1 FROM publication_queue q WHERE q.delivery=publication_copy.delivery "
                    "AND q.status='verified' AND q.verified_at>0)")
        .text(complete ? "removed" : "removing")
        .real(now_seconds())
        .text(id)
        .text(complete ? "removing" : "resident")
        .run();
    changed(state_.db_);
}

void Ledger::begin(const Ticket& t) {
    state_.grouped_write([&] {
        Sql(state_.db_, "UPDATE publication_queue SET status='sending',attempts=attempts+1,retry_at=0,reason=''"
                        " WHERE delivery=? AND status=? AND attempts=? AND verified_at=0")
            .text(t.id)
            .text(t.status)
            .integer(t.attempts)
            .run();
        changed(state_.db_);
    });
}

void Ledger::published(const Ticket& t) {
    state_.grouped_write([&] {
        Sql(state_.db_, "UPDATE publication_queue SET status='published',published_at=CASE WHEN published_at=0 THEN "
                        "? ELSE published_at END WHERE delivery=? AND status='sending' AND attempts=?")
            .real(now_seconds())
            .text(t.id)
            .integer(t.attempts + 1)
            .run();
        changed(state_.db_);
    });
}

void Ledger::verified(const Ticket& t) {
    state_.grouped_write([&] {
        Sql(state_.db_, "UPDATE publication_queue SET status='verified',reason='',retry_at=0,"
                        "verified_at=CASE WHEN verified_at=0 THEN ? ELSE verified_at END"
                        " WHERE delivery=? AND (status='published' OR verified_at>0)")
            .real(now_seconds())
            .text(t.id)
            .run();
        changed(state_.db_);
    });
}

void Ledger::defer(const Ticket& t, const std::string& reason, double retry_at) {
    state_.grouped_write([&] {
        require(identifier(reason) && (!t.verified_at || !retry_at), "invalid_deferral");
        Sql(state_.db_, "UPDATE publication_queue SET status=?,reason=?,retry_at=? WHERE delivery=?")
            .text(retry_at ? "uncertain" : "held")
            .text(reason)
            .real(retry_at)
            .text(t.id)
            .run();
        changed(state_.db_);
    });
}
}  // namespace ghn::publication
