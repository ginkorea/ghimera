#include "publication_research.hpp"
#include "publication_catalog.hpp"

#include <sqlite3.h>
#include "private_store.hpp"
#include "record_json.hpp"
#include "state.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;
namespace {
void check_effects(const Ticket& t) {
    require(t.attempts >= 0 && t.published_at >= 0 && t.verified_at >= 0, "invalid_publication_times");
    if (t.status == "queued") require(!t.attempts && !t.published_at && !t.verified_at, "invalid_publication_status");
    if (t.status == "published" || t.status == "verified" || t.verified_at > 0)
        require(t.published_at > 0 && t.attempts > 0, "missing_publication_receipt");
    require((t.status == "verified") == (t.verified_at > 0) || t.status == "held", "missing_verification_receipt");
}

void check_local(const Policy& p, const Manifest& m, const std::string& copy) {
    const auto& body = m.objects.front();
    const auto locate = p.local(m);
    if (body.role == "metadata") verify_metadata_source(m, locate);
    if (body.role == "result") verify_study_source(p, m, false);
    if (copy == "removing" || copy == "removed") {
        const auto name = locate(body);
        refuse_symlinks(name);
        const auto present = fs::exists(fs::symlink_status(name));
        require(!present || copy == "removing", "unexpected_publication_copy");
        if (!present) {
            // The projection was retired. Its independent source checked above
            // must still exist, as must any separately referenced original.
            for (size_t i = 1; i < m.objects.size(); ++i) {
                const auto& member = m.objects[i];
                auto f = open_member(locate(member), member.bytes);
                require(sha256_file(f.get(), member.bytes) == member.sha256, "original_mismatch");
            }
            return;
        }
    }
    verify(m, locate);
}
}  // namespace

void Ledger::audit(const fs::path& root, bool bundled, json::Value& report) const {
    std::lock_guard lock(state_.mu_);
    const auto marker = root / ".ghimera-producer";
    if (!installed()) {
        require(!fs::exists(fs::symlink_status(marker)) && !state_.has_column("publication_identity", "installation"),
                "missing_queue");
        return;
    }
    Policy p;
    p.state = root;
    p.out = root.parent_path() / "out";
    p.research = root.parent_path() / "research";
    p.originals = root.parent_path() / "originals";
    const auto identity = json::parse(read_private_file(marker, 1024));
    unique_fields(identity);
    p.producer = identity.str("producer");
    const auto owner = identity.str("installation");
    require(identifier(p.producer) && digest(owner), "invalid_publication_identity");
    if (bundled) require(p.installation() == owner, "producer_volume_mismatch");

    auto* db = state_.db_;
    Catalog catalog(state_);
    const bool archives = catalog.installed();
    Sql pin(db, "SELECT installation FROM publication_identity WHERE singleton=1");
    require(pin.step() && pin.bytes(0) == owner, "queue_volume_mismatch");
    for (const auto* table : {"publication_manifest", "publication_copy"}) {
        Sql orphan(db, "SELECT 1 FROM " + std::string(table) +
                           " x LEFT JOIN publication_queue q USING(delivery) WHERE q.delivery IS NULL LIMIT 1");
        require(!orphan.step(), "orphaned_publication");
    }
    Sql lost(db, "SELECT 1 FROM native_control c LEFT JOIN publication_queue q ON c.value=q.delivery "
                 "WHERE c.kind='publication-research' AND (q.delivery IS NULL OR q.mode!='research' OR "
                 "c.id!=q.subject) LIMIT 1");
    require(!lost.step(), "missing_research_publication");
    const auto installation = sha256_hex(owner);
    long long count = 0, pending = 0, projections = 0, reclaiming = 0, removed = 0;
    long long sequence = 0;
    std::string destination, previous;
    Sql rows(db, R"SQL(SELECT q.delivery,s.binding,s.producer,c.status,c.sha256
        FROM publication_queue q LEFT JOIN publication_stream s USING(destination)
        LEFT JOIN publication_copy c USING(delivery) ORDER BY q.destination,q.sequence)SQL");
    while (rows.step()) {
        const auto t = ticket(rows.bytes(0));
        const auto& m = t.manifest;
        require(!rows.null(1) && digest(rows.bytes(1)) && rows.bytes(2) == p.producer && m.producer == p.producer &&
                    m.installation_sha256 == installation,
                "stream_binding_changed");
        if (destination != m.destination) {
            destination = m.destination;
            previous.clear();
            sequence = 0;
        }
        require(m.sequence == ++sequence && m.previous_manifest_sha256 == previous, "publication_chain_mismatch");
        previous = sha256_hex(t.wire);
        check_effects(t);
        if (m.mode == "research")
            require(state_.control_get("publication-research", m.subject) == t.id, "missing_research_publication");
        const auto& body = m.objects.front();
        const bool projection = body.role == "metadata" || body.role == "result";
        const auto copy = rows.null(3) ? "" : rows.bytes(3);
        require(projection == !copy.empty(), "copy_receipt_mismatch");
        if (projection) {
            require(rows.bytes(4) == body.sha256, "copy_receipt_mismatch");
            if (copy != "resident") require(t.verified_at > 0, "unconfirmed_removal");
            ++projections;
            reclaiming += copy == "removing";
            removed += copy == "removed";
        }
        const auto retirement = archives ? catalog.retirement(t) : "";
        if (bundled && retirement.empty()) check_local(p, m, copy);
        if (bundled && !retirement.empty()) {
            const auto locate = p.local(m);
            bool present = false;
            for (const auto& member : m.objects) {
                require(member.role == "items" || member.role == "raw", "invalid_retirement_member");
                const auto path = locate(member);
                refuse_symlinks(path);
                if (member.role == "items") present = fs::exists(fs::symlink_status(path));
                if (!fs::exists(fs::symlink_status(path))) {
                    require(!present, "missing_live_original");
                    continue;
                }
                require(member.role == "raw" || retirement != "removed", "unexpected_retired_batch");
                require(sha256_file(open_member(path, member.bytes).get(), member.bytes) == member.sha256,
                        "retired_member_changed");
            }
            if (present) verify(m, locate);
        }
        pending += t.status != "verified";
        ++count;
    }
    report.set("publication_checkpoints", checkpoints());
    report.set("publication", ai::fields({{"producer", p.producer},
                                          {"deliveries", count},
                                          {"pending", pending},
                                          {"verified", count - pending},
                                          {"projections", projections},
                                          {"removing", reclaiming},
                                          {"removed", removed},
                                          {"checked_local", bundled ? count : 0}}));
    if (archives) {
        auto summary = catalog.audit();
        // The top-level field also holds private backup details in a packed restore.
        if (!report.has("archive")) report.set("archive", summary);
        report.find("publication")->set("archive", std::move(summary));
    }
}
}  // namespace ghn::publication
