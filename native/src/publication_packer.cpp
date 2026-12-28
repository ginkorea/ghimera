#include "publication_catalog.hpp"

#include <fcntl.h>
#include <sys/file.h>

#include "private_store.hpp"
#include "publication_recipient.hpp"
#include "record_json.hpp"
#include "state.hpp"

namespace ghn::publication {
namespace {
using ai::fields;
using json::Value;

// Split only on a declared capacity boundary. An invalid member always
// stops this batch. A pending reservation keeps its original interval.
Packed pack(const Policy& p, ArchiveBatch& work) {
    for (;;) {
        try {
            return pack_archive(p, work.entries);
        } catch (const Refusal& e) {
            const std::string_view reason = e.what();
            if (work.pending || work.entries.size() <= 1 ||
                (reason != "expanded_limit" && reason != "archive_expansion_limit" && reason != "archive_file_limit" &&
                 reason != "archive_source_limit"))
                throw;
            work.entries.resize(work.entries.size() / 2);
        }
    }
}

Value process(const Policy& p, Catalog& catalog, ArchiveBatch work, const std::string& token, bool automatic) {
    auto packed = pack(p, work);
    const auto& seal = packed.seal;
    const auto sha = seal.id();
    if (work.pending) require(sha == work.seal.id(), "archive_codec_changed");
    const auto& first = work.entries.front();
    auto result = fields({{"schema", "ghimera.archive-plan/1"},
                          {"destination", seal.destination},
                          {"first", seal.first},
                          {"through", work.entries.back().manifest.sequence},
                          {"producer", seal.producer},
                          {"approval_sha256", seal.approval},
                          {"archive_sha256", sha},
                          {"encoding", seal.encoding},
                          {"input", p.archive->input},
                          {"rows", seal.rows},
                          {"bytes", seal.bytes},
                          {"expanded_bytes", seal.expanded},
                          {"manifest_bytes", seal.wire().size()},
                          {"resume", work.pending},
                          {"review", ai::content_digest_of(p.archive->review())}});
    const auto review = ai::content_digest_of(result);
    result.set("review_sha256", review);
    result.set("applied", false);
    if (!automatic && token.empty()) return result;
    require(automatic || review == token, "stale_review");
    p.authorize_archive(first.manifest);
    if (!work.pending) catalog.reserve(seal, work.entries);
    publish_archive_member(p, first, seal.table_key(), packed.table);
    publish_archive_member(p, first, seal_key(sha), seal.wire());
    confirm_archive(p, seal, work.entries);
    catalog.confirm(seal);
    result.set("applied", true);
    return result;
}
}  // namespace

Value archive_pass(const Policy& p, const std::string& destination, long long after, const std::string& review,
                   const std::string& automatic_grant) {
    const bool automatic = !automatic_grant.empty();
    require(p.archive && (!automatic || p.archive->automatic), "archive_disabled");
    require(p.destinations.contains(destination) && after >= 0, "invalid_destination");
    p.check_active();
    require_unfenced(p.state);
    auto lease = open_private_file(p.state / ".ghimera-producer", O_RDONLY, 1024);
    require(!::flock(lease.get(), LOCK_EX | LOCK_NB), "archive_busy");
    State db(p.state, false, !automatic && review.empty());
    Ledger(db).check(p);
    Catalog catalog(db);
    ArchiveBatch chosen;
    for (const auto& m : p.grants) {
        if (automatic && automatic_grant != m.approval.id) continue;
        if (m.destination != destination || !p.archive->grants.contains(m.approval.id)) continue;
        auto work = catalog.next(*p.archive, m, after);
        if (work.entries.empty()) continue;
        const auto& first = work.entries.front();
        if (automatic && !work.pending && work.entries.size() < static_cast<size_t>(p.archive->max_entries) &&
            first.verified_at + p.archive->flush_seconds > now_seconds())
            continue;
        if (chosen.entries.empty() || first.manifest.sequence < chosen.entries.front().manifest.sequence)
            chosen = std::move(work);
    }
    if (chosen.entries.empty()) {
        require(review.empty(), "stale_review");
        return fields({{"schema", "ghimera.archive-plan/1"},
                       {"destination", destination},
                       {"after", after},
                       {"rows", 0},
                       {"applied", false},
                       {"reason", "no_eligible_batch"}});
    }
    return process(p, catalog, std::move(chosen), review, automatic);
}
}  // namespace ghn::publication
