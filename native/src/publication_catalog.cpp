#include "publication_catalog.hpp"

#include <sqlite3.h>
#include "private_store.hpp"
#include "record_json.hpp"
#include "state.hpp"
#include "strict.hpp"

namespace ghn::publication {
using ai::fields;
using json::Value;

Value inspection(const Policy& p, State& state) {
    auto report = Ledger(state).status(p.limits);
    if (!p.volumes.empty()) {
        report.set("volumes", p.usage());
        report.set("reusable_bytes", Catalog(state).reusable());
    }
    return report;
}

Value manage(const Policy& p, State& db, const std::string& action, const Value& request) {
    strict::Model input(request, "publication");
    auto target = input.str("destination", "", true);
    require(p.destinations.contains(target), "invalid_destination");
    const auto after = input.integer("after", 0, 0);
    if (action == "receipts") {
        input.finish();
        return Catalog(db).receipts(target, after);
    }
    const auto token = input.str("apply_sha256", "");
    input.finish();
    require(token.empty() || digest(token), "invalid_approval");
    require(action == "archive" || action == "retire", "invalid_action");
    return action == "archive" ? archive_pass(p, target, after, token) : retire_pass(p, target, after, token);
}

long long Catalog::reusable() const {
    std::lock_guard lock(state_.mu_);
    Sql usage(state_.db_, "SELECT page_size*freelist_count FROM pragma_page_size(),pragma_freelist_count()");
    require(usage.step(), "page_accounting_unavailable");
    return usage.number(0);
}

void Catalog::install() {
    if (installed()) {
        if (!state_.has_column("publication_archive_issue", "cursor")) {
            state_.exec("ALTER TABLE publication_archive_issue ADD COLUMN cursor INTEGER NOT NULL DEFAULT 0;"
                        "ALTER TABLE publication_archive_issue ADD COLUMN boundary INTEGER NOT NULL DEFAULT 0;");
        }
        return;
    }
    // Keep the old queue layout usable until an operator opts into archives.
    state_.exec(R"SQL(
ALTER TABLE publication_queue ADD COLUMN archive TEXT;
ALTER TABLE publication_queue ADD COLUMN retirement TEXT;
ALTER TABLE publication_queue ADD COLUMN retired_at REAL NOT NULL DEFAULT 0;
CREATE INDEX publication_resident ON publication_queue(approval,sequence) WHERE archive IS NOT NULL AND retired_at=0;
CREATE INDEX publication_unpacked ON publication_queue(approval,sequence)
    WHERE status='verified' AND archive IS NULL;
CREATE INDEX publication_packed ON publication_queue(archive,sequence)
    WHERE archive IS NOT NULL;
CREATE TABLE publication_archive(
    sha TEXT PRIMARY KEY, wire TEXT NOT NULL, destination TEXT NOT NULL, approval TEXT NOT NULL,
    first INTEGER NOT NULL, last INTEGER NOT NULL, created REAL NOT NULL, confirmed REAL NOT NULL DEFAULT 0,
    UNIQUE(destination,first)) WITHOUT ROWID;
CREATE INDEX publication_sealing ON publication_archive(approval,first) WHERE confirmed=0;
CREATE TABLE publication_archive_issue(approval TEXT NOT NULL,retiring INTEGER NOT NULL,reason TEXT NOT NULL,
    observed REAL NOT NULL,sequence INTEGER NOT NULL,cursor INTEGER NOT NULL DEFAULT 0,
    boundary INTEGER NOT NULL DEFAULT 0,PRIMARY KEY(approval,retiring)) WITHOUT ROWID;
)SQL");
}

bool Catalog::installed() const {
    std::lock_guard lock(state_.mu_);
    const bool present = state_.has_column("publication_archive", "confirmed");
    require(state_.has_column("publication_queue", "retirement") == present &&
                state_.has_column("publication_queue", "archive") == present,
            "missing_archive_catalog");
    return present;
}

Value Catalog::status() const {
    std::lock_guard lock(state_.mu_);
    Sql rows(state_.db_, "SELECT count(*),sum(confirmed=0),sum(CASE WHEN confirmed>0 THEN last-first+1 ELSE 0 END),"
                         "max(confirmed) FROM publication_archive");
    require(rows.step(), "archive_catalog_error");
    Sql copies(state_.db_, "SELECT count(*) FILTER(WHERE retired_at>0),count(*) FILTER(WHERE retired_at=0) FROM "
                           "publication_queue WHERE retirement IS NOT NULL");
    require(copies.step(), "archive_catalog_error");
    auto issues = Value::array();
    Sql alerts(
        state_.db_,
        "SELECT approval,retiring,reason,observed,sequence FROM publication_archive_issue ORDER BY observed LIMIT 32");
    while (alerts.step())
        issues.push(fields({{"approval_sha256", alerts.bytes(0)},
                            {"operation", alerts.number(1) ? "retire" : "archive"},
                            {"reason", alerts.bytes(2)},
                            {"since", alerts.real_at(3)},
                            {"sequence", alerts.number(4)}}));
    return fields({{"issues", std::move(issues)},
                   {"retired", copies.number(0)},
                   {"retiring", copies.number(1)},
                   {"batches", rows.number(0)},
                   {"unconfirmed", rows.number(1)},
                   {"deliveries", rows.number(2)},
                   {"last_confirmed_at", rows.real_at(3)}});
}

Value Catalog::receipts(const std::string& destination, long long after) const {
    std::lock_guard lock(state_.mu_);
    require(installed(), "archive_prepare_required");
    Sql rows(
        state_.db_,
        "SELECT sha,wire,confirmed FROM publication_archive WHERE destination=? AND first>? ORDER BY first LIMIT 128");
    rows.text(destination).integer(after);
    auto array = Value::array();
    while (rows.step()) {
        auto seal = Seal::parse(rows.bytes(1), rows.bytes(0));
        require(seal.destination == destination, "archive_catalog_error");
        array.push(fields({{"first", seal.first},
                           {"through", seal.first + seal.manifests.size() - 1},
                           {"archive_sha256", rows.bytes(0)},
                           {"confirmed_at", rows.real_at(2)},
                           {"rows", seal.rows},
                           {"encoding", seal.encoding},
                           {"bytes", seal.bytes},
                           {"expanded_bytes", seal.expanded}}));
    }
    return fields(
        {{"schema", "ghimera.archive-receipts/1"}, {"destination", destination}, {"batches", std::move(array)}});
}

ArchiveBatch Catalog::batch(const std::string& sha) const {
    std::lock_guard lock(state_.mu_);
    Sql row(state_.db_,
            "SELECT wire,confirmed,destination,approval,first,last,created FROM publication_archive WHERE sha=?");
    require(row.text(sha).step(), "missing_archive_receipt");
    ArchiveBatch result;
    result.seal = Seal::parse(row.bytes(0), sha);
    const auto& seal = result.seal;
    result.confirmed = row.real_at(1);
    result.pending = result.confirmed == 0;
    require(result.confirmed >= 0 && row.real_at(6) > 0 && row.bytes(2) == seal.destination &&
                row.bytes(3) == seal.approval && row.number(4) == seal.first &&
                row.number(5) == seal.first + static_cast<long long>(seal.manifests.size()) - 1,
            "archive_catalog_error");
    Ledger ledger(state_);
    Sql members(state_.db_, "SELECT delivery FROM publication_queue WHERE archive=? ORDER BY sequence");
    members.text(sha);
    size_t bytes = 0;
    long long rows = 0;
    while (members.step()) {
        auto t = ledger.ticket(members.bytes(0));
        seal.check(t, result.entries.size());
        bytes += t.wire.size();
        require(bytes <= max_manifest && t.verified_at > 0 && t.published_at > 0, "archive_receipt_mismatch");
        rows += t.manifest.records;
        result.entries.push_back(std::move(t));
    }
    require(seal.rows == rows && seal.manifests.size() == result.entries.size(), "archive_delivery_missing");
    return result;
}

ArchiveBatch Catalog::next(const ArchivePolicy& policy, const Manifest& grant, long long after) const {
    std::lock_guard lock(state_.mu_);
    Sql pending(
        state_.db_,
        "SELECT sha FROM publication_archive WHERE approval=? AND confirmed=0 AND first>? ORDER BY first LIMIT 1");
    pending.text(grant.approval.sha256).integer(after);
    if (pending.step()) return batch(pending.bytes(0));
    ArchiveBatch result;
    Sql rows(state_.db_, "SELECT delivery,sequence FROM publication_queue WHERE status='verified' AND archive IS NULL "
                         "AND approval=? AND sequence>? ORDER BY sequence LIMIT ?");
    rows.text(grant.approval.sha256).integer(after).integer(policy.max_entries);
    auto left = policy.max_read_bytes;
    auto records = policy.max_rows;
    long long manifest_limit = max_manifest;
    while (rows.step()) {
        const auto& current = result.entries;
        if (!current.empty() && rows.number(1) - 1 != current.back().manifest.sequence) break;
        auto t = Ledger(state_).ticket(rows.bytes(0));
        records -= t.manifest.records;
        left -= 2 * (receipt_size(t) + t.manifest.objects.front().bytes);
        manifest_limit -= t.wire.size();
        if (!current.empty() && (records < 0 || left < 0 || manifest_limit < 0 ||
                                 t.manifest.objects.front().bytes > policy.max_file_bytes ||
                                 t.manifest.format != current.front().manifest.format))
            break;
        result.entries.push_back(std::move(t));
    }
    return result;
}

void Catalog::reserve(const Seal& seal, const std::vector<Ticket>& entries) {
    const auto sha = seal.id();
    state_.transaction([&] {
        Sql(state_.db_,
            "INSERT INTO publication_archive(sha,wire,destination,approval,first,last,created) VALUES(?,?,?,?,?,?,?)")
            .text(sha)
            .text(seal.wire())
            .text(seal.destination)
            .text(seal.approval)
            .integer(seal.first)
            .integer(seal.first + entries.size() - 1)
            .real(now_seconds())
            .run();
        for (const auto& t : entries) {
            Sql(state_.db_,
                "UPDATE publication_queue SET archive=? WHERE delivery=? AND archive IS NULL AND status='verified'")
                .text(sha)
                .text(t.id)
                .run();
            require(sqlite3_changes(state_.db_) == 1, "archive_already_reserved");
        }
        batch(sha);
    });
}

void Catalog::confirm(const Seal& seal) {
    state_.transaction([&] {
        Sql(state_.db_, "UPDATE publication_archive SET confirmed=? WHERE sha=? AND confirmed=0 AND wire=?")
            .real(now_seconds())
            .text(seal.id())
            .text(seal.wire())
            .run();
        require(sqlite3_changes(state_.db_) == 1, "archive_receipt_conflict");
        Sql(state_.db_,
            "DELETE FROM publication_archive_issue WHERE approval=? AND retiring=0 AND sequence BETWEEN ? AND ?")
            .text(seal.approval)
            .integer(seal.first)
            .integer(seal.first + seal.manifests.size() - 1)
            .run();
    });
}

ArchiveBatch Catalog::retirement_batch(const std::string& approval, long long after) const {
    std::lock_guard lock(state_.mu_);
    Sql eligible(state_.db_, "SELECT q.archive FROM publication_queue q JOIN publication_archive a ON a.sha=q.archive "
                             "WHERE q.archive IS NOT NULL AND q.retired_at=0 AND q.approval=? AND q.sequence>? "
                             "AND a.confirmed>0 ORDER BY q.sequence LIMIT 1");
    if (!eligible.text(approval).integer(after).step()) return {};
    return batch(eligible.bytes(0));
}

namespace {
std::string retirement_proof(const Ticket& t, const std::string& seal) {
    return sha256_hex("ghimera.retirement/1\n" + seal + "\n" + t.wire);
}
}  // namespace

std::string Catalog::retirement(const Ticket& t) const {
    std::lock_guard lock(state_.mu_);
    Sql row(state_.db_, "SELECT q.retirement,q.retired_at,a.sha,a.wire,a.confirmed FROM publication_queue q "
                        "LEFT JOIN publication_archive a ON a.sha=q.archive WHERE q.delivery=?");
    require(row.text(t.id).step(), "missing_delivery");
    const auto when = row.real_at(1);
    if (row.null(0)) {
        require(!when, "missing_retirement");
        return {};
    }
    const auto& m = t.manifest;
    require(row.real_at(4) > 0 && t.verified_at > 0 && (m.mode == "standing" || m.mode == "request") &&
                m.approval.originals == "required" && !m.approval.protected_data,
            "unconfirmed_retirement");
    const auto seal = Seal::parse(row.bytes(3), row.bytes(2));
    require(m.sequence >= seal.first, "retirement_sequence");
    seal.check(t, m.sequence - seal.first);
    const auto proof = retirement_proof(t, row.bytes(2));
    if (when > 0) {
        require(row.bytes(0) == proof, "retirement_receipt_mismatch");
        return "removed";
    }
    const auto intent = row.bytes(0);
    require(!when && intent.size() == 65 + 64 * m.objects.size() && intent[64] == ':' &&
                intent.find_first_not_of("0123456789abcdef", 65) == std::string::npos && intent.substr(0, 64) == proof,
            "retirement_intent_mismatch");
    return intent.substr(65);
}

bool Catalog::retired_receipt(const std::string& delivery, const Value& key) const {
    if (!digest(delivery) || !installed()) return false;
    auto t = Ledger(state_).ticket(delivery);
    if (retirement(t).empty()) return false;
    const auto& part = t.manifest.objects.front();
    require(part.role == "items" && key.str("key") == part.name && key.integer("bytes", -1) == part.bytes &&
                key.str("sha256") == part.sha256,
            "retirement_batch_mismatch");
    return true;
}

bool Catalog::busy(const std::string& source) const {
    std::lock_guard lock(state_.mu_);
    Sql row(state_.db_, "SELECT 1 FROM native_outbox WHERE source=? AND attempt_count>0 LIMIT 1");
    return row.text(source).step();
}

void Catalog::mark(const Ticket& t, const std::string& identity, bool complete) {
    std::lock_guard lock(state_.mu_);
    Sql row(state_.db_, "SELECT archive FROM publication_queue WHERE delivery=?");
    require(row.text(t.id).step() && digest(row.bytes(0)) && identity.size() == 64 * t.manifest.objects.size() &&
                identity.find_first_not_of("0123456789abcdef") == std::string::npos,
            "invalid_retirement");
    const auto proof = retirement_proof(t, row.bytes(0));
    const auto intent = proof + ":" + identity;
    if (complete) {
        Sql(state_.db_, "UPDATE publication_queue SET retired_at=?,retirement=? WHERE delivery=? AND "
                        "retirement=? AND retired_at=0 AND status='verified'")
            .real(now_seconds())
            .text(proof)
            .text(t.id)
            .text(intent)
            .run();
    } else {
        Sql(state_.db_, "UPDATE publication_queue SET retirement=? WHERE delivery=? AND retirement IS NULL "
                        "AND retired_at=0 AND status='verified'")
            .text(intent)
            .text(t.id)
            .run();
    }
    require(sqlite3_changes(state_.db_) == 1, "retirement_changed");
    if (complete)
        Sql(state_.db_, "DELETE FROM publication_archive_issue WHERE approval=? AND retiring=1 AND sequence=?")
            .text(t.manifest.approval.sha256)
            .integer(t.manifest.sequence)
            .run();
}

ArchiveTurn Catalog::due(const Manifest& grant, bool retiring, const ArchivePolicy& policy) {
    std::lock_guard lock(state_.mu_);
    long long after = 0, boundary = 0, held = 0;
    {
        Sql retry(state_.db_, "SELECT cursor,boundary FROM publication_archive_issue WHERE approval=? AND retiring=?");
        if (retry.text(grant.approval.sha256).integer(retiring).step()) {
            after = retry.number(0);
            boundary = retry.number(1);
        }
    }
    // Successful work leaves the ready set. On failure visit the remaining
    // backlog once, then retry the oldest before chasing newer arrivals.
    auto first = ready(grant, retiring, after, policy, held);
    if (after && (!first || first > boundary)) {
        boundary = 0;
        first = ready(grant, retiring, 0, policy, held);
    }
    if (held) issue(grant, true, held, "held");
    return {first, boundary};
}

long long Catalog::ready(const Manifest& grant, bool retiring, long long after, const ArchivePolicy& policy,
                         long long& held) const {
    const auto& approval = grant.approval.sha256;
    if (retiring) {
        // Retirement verifies the whole seal. After a failure visit another seal or
        // wrap to its first eligible member, never into the middle of the failed seal.
        Sql first(state_.db_,
                  "SELECT q.sequence,q.delivery FROM publication_queue q JOIN publication_archive a ON q.archive=a.sha "
                  "WHERE q.archive IS NOT NULL AND q.retired_at=0 AND q.approval=?1 AND q.sequence>?2 AND "
                  "a.first>?2 AND a.confirmed>0 AND q.verified_at<=?3 ORDER BY q.sequence");
        first.text(approval).integer(after).real(now_seconds() - policy.retire->min_age_seconds);
        while (first.step()) {
            if (!policy.retire->holds.contains(first.bytes(1))) return first.number(0);
            if (!held || first.number(0) < held) held = first.number(0);
        }
        return 0;
    }
    Sql pending(
        state_.db_,
        "SELECT first FROM publication_archive WHERE approval=? AND confirmed=0 AND first>? ORDER BY first LIMIT 1");
    if (pending.text(approval).integer(after).step()) return pending.number(0);
    Sql first(state_.db_,
              "SELECT min(sequence),min(verified_at),count(*) FROM (SELECT sequence,verified_at FROM publication_queue "
              "WHERE approval=? AND status='verified' AND archive IS NULL AND sequence>? ORDER BY sequence LIMIT ?)");
    first.text(approval).integer(after).integer(policy.max_entries);
    if (!first.step() || !first.number(2) ||
        (first.number(2) < policy.max_entries && first.real_at(1) + policy.flush_seconds > now_seconds()))
        return 0;
    return first.number(0);
}

void Catalog::issue(const Manifest& m, bool retiring, long long sequence, const std::string& reason,
                    long long boundary) {
    if (reason.empty()) return;
    std::lock_guard lock(state_.mu_);
    const auto& approval = m.approval.sha256;
    auto oldest = sequence;
    auto why = reason;
    auto observed = now_seconds();
    const bool hold = reason == "held";
    if (!hold && !boundary) {
        Sql latest(state_.db_, "SELECT max(sequence) FROM publication_queue WHERE destination=?");
        require(latest.text(m.destination).step() && latest.number(0) >= sequence, "archive_catalog_error");
        boundary = latest.number(0);
    }
    const auto cursor = hold ? 0 : sequence;
    {
        Sql current(state_.db_, "SELECT sequence,reason,observed,cursor,boundary FROM publication_archive_issue "
                                "WHERE approval=? AND retiring=?");
        current.text(approval).integer(retiring);
        if (current.step() &&
            (current.number(0) < sequence || (current.number(0) == sequence && current.bytes(1) == reason))) {
            if (hold || (current.number(3) == cursor && current.number(4) == boundary)) return;
            oldest = current.number(0);
            why = current.bytes(1);
            observed = current.real_at(2);
        }
    }
    state_.transaction([&] {
        Sql(state_.db_, "INSERT OR REPLACE INTO publication_archive_issue "
                        "(approval,retiring,reason,observed,sequence,cursor,boundary) VALUES(?,?,?,?,?,?,?)")
            .text(approval)
            .integer(retiring)
            .text(why)
            .real(observed)
            .integer(oldest)
            .integer(cursor)
            .integer(hold ? 0 : boundary)
            .run();
    });
}

Value Catalog::audit() const {
    std::lock_guard lock(state_.mu_);
    Sql orphan(state_.db_, "SELECT 1 FROM publication_queue q LEFT JOIN publication_archive a ON q.archive=a.sha "
                           "WHERE q.archive IS NOT NULL AND a.sha IS NULL LIMIT 1");
    require(!orphan.step(), "missing_archive_receipt");
    Sql rows(state_.db_, "SELECT sha FROM publication_archive");
    while (rows.step())
        batch(rows.bytes(0));
    return status();
}
}  // namespace ghn::publication
