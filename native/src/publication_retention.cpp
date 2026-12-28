#include "publication_worker.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <map>

#include "collector_lease.hpp"
#include "private_store.hpp"
#include "publication_research.hpp"
#include "record_json.hpp"

namespace ghn::publication {
namespace {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;

Descriptor exclusive(const fs::path& directory) {
    Descriptor lease(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    require(lease && !::flock(lease.get(), LOCK_EX | LOCK_NB), "publication_store_active");
    return lease;
}

struct Candidate {
    fs::path path;
    std::string digest;
    long long allocated = 0, length = 0;
    bool missing = false;
};

// Only generated projections have a replacement already inside the local
// installation. The feed or sealed study from which they came is retained.
Candidate check(const Policy& policy, const Ticket& ticket, const Copy& copy) {
    const auto& m = ticket.manifest;
    const auto& body = m.objects.front();
    const auto locate = policy.local(m);
    require(ticket.status == "verified" && ticket.verified_at > 0 && ticket.published_at > 0, "unconfirmed_delivery");
    require(m.sequence == copy.sequence && ticket.id == copy.delivery && copy.sha256 == body.sha256 && !copy.shared,
            "copy_changed");
    if (body.role == "metadata") {
        verify_metadata_source(m, locate);
    } else {
        require(body.role == "result" && m.mode == "research", "original_required");
        verify_study_source(policy, m, true);
    }
    Candidate result{locate(body), sha256_hex(ticket.wire)};
    refuse_symlinks(result.path);
    struct stat info{};
    if (::lstat(result.path.c_str(), &info)) {
        require(errno == ENOENT && copy.status == "removing", "missing_copy");
        result.missing = true;
    } else {
        require(S_ISREG(info.st_mode) && info.st_nlink == 1 && info.st_uid == ::geteuid(), "shared_copy");
        auto file = open_member(result.path, body.bytes);
        require(sha256_file(file.get(), body.bytes) == body.sha256, "local_substitution");
        result.allocated = info.st_blocks * 512;
        result.length = info.st_size;
    }
    check_receipt(policy, ticket);
    return result;
}

using Parents = std::map<fs::path, Descriptor>;

void remove_copy(const Policy& policy, Ledger& ledger, const Copy& copy, const std::string& expected,
                 Parents& parents) {
    const auto current = Policy::load(policy.path);
    require(current.retention == policy.retention, "retention_changed");
    current.check_active();
    auto ticket = ledger.ticket(copy.delivery);
    auto item = check(policy, ticket, copy);
    require(item.digest == expected, "copy_changed");
    const auto parent = item.path.parent_path();
    auto& directory = parents[parent];
    if (!directory) {
        directory.reset(::open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        require(bool(directory), "storage_unavailable");
    }
    if (!item.missing) {
        const auto name = item.path.filename();
        auto file = open_member(item.path, item.length);
        struct stat held{}, named{};
        require(!::fstat(fileno(file.get()), &held) &&
                    sha256_file(file.get(), item.length) == ticket.manifest.objects.front().sha256 &&
                    !::fstatat(directory.get(), name.c_str(), &named, AT_SYMLINK_NOFOLLOW) && named.st_nlink == 1 &&
                    held.st_dev == named.st_dev && held.st_ino == named.st_ino,
                "copy_changed");
        require(!::unlinkat(directory.get(), name.c_str(), 0), "cannot_remove_copy");
    }
}

void apply(const Policy& policy, State& db, Ledger& ledger, const std::vector<std::pair<Copy, std::string>>& selected) {
    if (selected.empty()) return;
    // A committed intent covers both present and absent files during recovery.
    // Keep network checks outside SQLite and settle only after all directories sync.
    db.transaction([&] {
        for (const auto& [copy, _] : selected)
            if (copy.status == "resident") ledger.mark_copy(copy.delivery, false);
    });
    Parents parents;
    for (const auto& [copy, expected] : selected)
        remove_copy(policy, ledger, copy, expected, parents);
    for (const auto& [_, directory] : parents)
        require(!::fsync(directory.get()), "copy_sync_failed");
    db.transaction([&] {
        for (const auto& [copy, _] : selected)
            ledger.mark_copy(copy.delivery, true);
    });
}
}  // namespace

json::Value reclaim(const Policy& policy, const std::string& destination, long long after, const std::string& token) {
    require(policy.retention.has_value(), "retention_disabled");
    require(policy.destinations.contains(destination) && after >= 0, "invalid_destination");
    policy.check_active();
    CollectorLease collector;
    collector.acquire(policy.state, false);
    auto publisher = exclusive(policy.state);
    auto research = policy.research.empty() ? Descriptor{} : exclusive(policy.research);
    require(fs::is_regular_file(fs::symlink_status(policy.state / "watch-state.sqlite3")), "missing_queue");
    State db(policy.state, false, token.empty());
    Ledger ledger(db);
    ledger.check(policy);
    auto items = Value::array();
    std::vector<std::pair<Copy, std::string>> selected;
    const auto& limits = *policy.retention;
    const auto before = now_seconds() - limits.min_age_seconds;
    long long through = after, allocated = 0, bytes = 0, readback = 0;
    const auto candidates = ledger.copies(destination, after, limits.max_entries);
    for (const auto& copy : candidates) {
        const auto ticket = ledger.ticket(copy.delivery);
        require(copy.sequence == through + 1, "sequence_gap");
        // Apply rebuilds the review, then rechecks each destination immediately
        // before unlink. Reserve both passes so the preview fits the same cap.
        const auto receipt = ticket.wire.size() + ticket.manifest.owner().size();
        const auto needed = 2 * (ticket.manifest.transferred() + static_cast<long long>(receipt));
        std::string reason;
        if (copy.status == "original")
            reason = "source_evidence";
        else if (copy.status == "removed")
            reason = "already_removed";
        else if (ticket.status != "verified")
            reason = "unconfirmed_delivery";
        else if (copy.shared)
            reason = "shared_copy";
        else if (ticket.verified_at > before)
            reason = "retention_period";
        else if (needed > limits.max_bytes)
            reason = "readback_limit";
        else if (needed > limits.max_bytes - readback)
            break;
        else {
            readback += needed;
            try {
                const auto item = check(policy, ticket, copy);
                bytes += item.length;
                allocated += item.allocated;
                selected.emplace_back(copy, item.digest);
                reason = item.missing ? "resume_removal" : "verified_projection";
            } catch (const Refusal& error) {
                reason = identifier(error.what()) ? error.what() : "verification_failed";
            } catch (const std::exception&) {
                reason = "verification_failed";
            }
        }
        through = copy.sequence;
        items.push(fields({{"delivery_id", copy.delivery},
                           {"sequence", through},
                           {"reason", reason},
                           {"manifest_sha256", sha256_hex(ticket.wire)}}));
    }
    auto report = fields({{"schema", "ghimera.copy-reclamation/1"},
                          {"producer", policy.producer},
                          {"destination", destination},
                          {"after", after},
                          {"through", through},
                          {"entries", std::move(items)},
                          {"eligible", selected.size()},
                          {"bytes", bytes},
                          {"allocated_bytes", allocated},
                          {"readback_budget_used", readback},
                          {"min_age_seconds", limits.min_age_seconds},
                          {"max_entries", limits.max_entries},
                          {"max_bytes", limits.max_bytes}});
    const auto digest = ai::content_digest_of(report);
    if (!token.empty()) {
        require(digest == token, "stale_review");
        apply(policy, db, ledger, selected);
    }
    report.set("review_sha256", digest);
    report.set("applied", !token.empty());
    return report;
}
}  // namespace ghn::publication
