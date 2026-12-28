#include "publication_catalog.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "private_store.hpp"
#include "record_json.hpp"
#include "state.hpp"

namespace ghn::publication {
namespace {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;
constexpr auto directory_flags = O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC;

Descriptor exclusive(const fs::path& root) {
    Descriptor fd(::open(root.c_str(), directory_flags));
    require(fd && !::flock(fd.get(), LOCK_EX | LOCK_NB), "publication_busy");
    return fd;
}

std::string stamp(const struct stat& s) {
    return ai::content_digest_of(fields({{"device", s.st_dev},
                                         {"inode", s.st_ino},
                                         {"bytes", s.st_size},
                                         {"seconds", s.st_ctim.tv_sec},
                                         {"nanoseconds", s.st_ctim.tv_nsec}}));
}

struct Candidate {
    const Ticket* ticket;
    std::string identity;
    bool resume;
    long long bytes = 0, allocated = 0;
    std::set<size_t> retained;
};

const std::string keep_shared(64, '0');

// A matching hash may be shared with an unrelated watch or an older
// local-only writer. Inspect actual references, including .shipped batches.
class References {
public:
    explicit References(const ArchiveBatch& batch) {
        for (const auto& t : batch.entries)
            for (const auto& part : t.manifest.objects)
                if (part.role == "raw") owners_.try_emplace(part.name, 0);
    }

    void inspect(const ArchiveRun& run) {
        const auto& root = run.policy.out;
        const auto& policy = *run.policy.archive->retire;
        if (owners_.empty()) return;
        auto budget = policy.max_scan_bytes;
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            run.check();
            const auto& file = entry.path();
            require(++files <= policy.max_scan_files, "reference_scan_limit");
            require(!entry.is_symlink(), "ambiguous_reference");
            if (!file.filename().string().ends_with(".items.jsonl.gz")) continue;
            std::set<long long*> seen;
            require(entry.is_regular_file() && entry.file_size() <= static_cast<uintmax_t>(budget),
                    "reference_scan_limit");
            std::string line;
            read_gzip(file, entry.file_size(), budget, [&](std::string_view bytes) {
                budget -= bytes.size();
                while (!bytes.empty()) {
                    const auto end = bytes.find('\n');
                    line += bytes.substr(0, end);
                    require(line.size() <= max_line, "reference_scan_limit");
                    if (end == bytes.npos) break;
                    auto row = json::parse(line);
                    unique_fields(row);
                    const auto* provider = row.find("provider_record");
                    const auto* raw = provider ? provider->find("raw") : nullptr;
                    if (raw && raw->has("key")) {
                        const auto it = owners_.find(raw->str("key"));
                        if (it != owners_.end()) seen.insert(&it->second);
                    }
                    line.clear();
                    bytes.remove_prefix(end + 1);
                }
            });
            require(line.empty(), "ambiguous_reference");
            for (auto* count : seen)
                ++*count;
        }
        expanded = policy.max_scan_bytes - budget;
    }

    // Deduct only a verified item that is about to disappear. Protected,
    // pending, older and local-only batches keep their original.
    bool release(const Member& member, bool present) {
        auto& owners = owners_.at(member.name);
        if (present) {
            if (!owners) throw PrivateStoreError("inconsistent reference count");
            --owners;
        }
        return owners == 0;
    }

    long long files = 0, expanded = 0;

private:
    std::map<std::string, long long> owners_;
};

Candidate inspect(const Policy& p, Catalog& catalog, const Ticket& t, References& refs) {
    const auto& r = *p.archive->retire;
    const auto& m = t.manifest;
    const auto prior = catalog.retirement(t);
    require(prior != "removed", "already_removed");
    require(r.grants.contains(m.approval.id) && !r.holds.contains(t.id), "held");
    require(!catalog.busy(m.source), "pending_local_delivery");
    require(t.status == "verified" && t.verified_at > 0 && t.verified_at + r.min_age_seconds <= now_seconds(),
            "retention_period");
    require((m.mode == "standing" || m.mode == "request") && m.approval.originals == "required" &&
                !m.approval.protected_data && m.objects.front().role == "items" && m.objects.size() <= 4096,
            "local_replay_required");
    const auto locate = p.local(m);
    Candidate result{&t, {}, !prior.empty(), 0, 0, {}};
    bool present = false;
    std::vector<std::pair<long long, long long>> sizes;
    size_t index = 0;
    for (const auto& part : m.objects) {
        require((index == 0 && part.role == "items") || (index && part.role == "raw"), "local_replay_required");
        const auto path = locate(part);
        require(path == p.out / part.name, "shared_copy");
        refuse_symlinks(path);
        const auto expected = result.resume ? prior.substr(64 * index, 64) : "";
        struct stat info{};
        if (::lstat(path.c_str(), &info)) {
            require(errno == ENOENT && result.resume && !present, "missing_copy");
            result.identity += expected;
        } else {
            if (!index) present = true;
            require(S_ISREG(info.st_mode) && info.st_nlink == 1 && info.st_uid == ::geteuid(), "shared_copy");
            require(sha256_file(open_member(path, part.bytes).get(), part.bytes) == part.sha256, "local_substitution");
            result.identity += index && expected == keep_shared ? keep_shared : stamp(info);
        }
        sizes.emplace_back(info.st_size, info.st_blocks * 512);
        ++index;
    }
    if (result.resume) require(prior == result.identity, "local_identity_changed");
    if (present) verify(m, locate);
    for (size_t i = 0; i < m.objects.size(); ++i) {
        if (i && (!refs.release(m.objects[i], present) || result.identity.compare(i * 64, 64, keep_shared) == 0)) {
            if (!result.resume) result.identity.replace(i * 64, 64, keep_shared);
            result.retained.insert(i);
            continue;
        }
        result.bytes += sizes[i].first;
        result.allocated += sizes[i].second;
    }
    return result;
}

struct Plan {
    std::vector<Candidate> selected;
    Value report;
    std::string token;
};

Plan plan(const ArchiveRun& run, Catalog& catalog, const ArchiveBatch& batch, long long after) {
    const auto& p = run.policy;
    auto locked = exclusive(p.out);
    References refs(batch);
    refs.inspect(run);
    Plan result;
    auto entries = Value::array();
    long long bytes = 0, allocated = 0;
    for (const auto& t : batch.entries) {
        run.check();
        if (t.manifest.sequence <= after) continue;
        auto entry = fields({{"delivery_id", t.id}, {"sequence", t.manifest.sequence}});
        try {
            auto item = inspect(p, catalog, t, refs);
            entry.set("reason", item.resume ? "resume_retirement" : "verified_replacement");
            entry.set("identity_sha256", sha256_hex(item.identity));
            entry.set("shared_originals", item.retained.size());
            bytes += item.bytes;
            allocated += item.allocated;
            result.selected.push_back(std::move(item));
        } catch (const Refusal& e) {
            entry.set("reason", identifier(e.what()) ? e.what() : "verification_failed");
        }
        entries.push(std::move(entry));
    }
    result.report = fields({{"schema", "ghimera.retirement-plan/1"},
                            {"producer", p.producer},
                            {"destination", batch.seal.destination},
                            {"archive_sha256", batch.seal.id()},
                            {"review", ai::content_digest_of(p.archive->review())},
                            {"after", after},
                            {"through", batch.entries.back().manifest.sequence},
                            {"entries", std::move(entries)},
                            {"eligible", result.selected.size()},
                            {"bytes", bytes},
                            {"allocated_bytes", allocated},
                            {"scanned_files", refs.files},
                            {"scanned_record_bytes", refs.expanded}});
    result.token = ai::content_digest_of(result.report);
    result.report.set("review_sha256", result.token);
    result.report.set("applied", false);
    return result;
}

void unlink_member(const Policy& p, const Ticket& t, const Member& part, const std::string& expected) {
    const auto path = p.out / part.name;
    refuse_symlinks(path);
    const auto leaf = path.filename();
    Descriptor fd(::open(path.parent_path().c_str(), directory_flags));
    require(static_cast<bool>(fd), "copy_changed");
    struct stat named{};
    if (!::fstatat(fd.get(), leaf.c_str(), &named, AT_SYMLINK_NOFOLLOW)) {
        auto file = open_member(path, part.bytes);
        struct stat held{};
        require(!::fstat(fileno(file.get()), &held) && stamp(held) == expected &&
                    sha256_file(file.get(), part.bytes) == part.sha256,
                "copy_changed");
        p.authorize_archive(t.manifest);
        require(!::fstatat(fd.get(), leaf.c_str(), &named, AT_SYMLINK_NOFOLLOW) && named.st_nlink == 1 &&
                    stamp(named) == expected,
                "copy_changed");
        require(!::unlinkat(fd.get(), leaf.c_str(), 0), "cannot_remove_copy");
    } else
        require(errno == ENOENT, "copy_changed");
    // The item must be durably absent before the first original disappears.
    require(!::fsync(fd.get()), "copy_sync_failed");
}

void apply(ArchiveRun& run, State& db, Catalog& catalog, const ArchiveBatch& batch, Plan& plan) {
    const auto& p = run.policy;
    if (plan.selected.empty()) return;
    run.check();
    auto allowance = run.remaining - batch.seal.bytes - static_cast<long long>(batch.seal.wire().size());
    for (const auto& entry : batch.entries) {
        allowance -= receipt_size(entry) + entry.manifest.objects.front().bytes;
        require(allowance >= 0, "archive_read_limit");
    }
    db.transaction([&] {
        for (const auto& item : plan.selected)
            if (!item.resume) catalog.mark(*item.ticket, item.identity, false);
    });
    // Keep recipient I/O outside SQLite transactions and spool locks.
    confirm_archive(run, batch.seal, batch.entries);
    auto locked = exclusive(p.out);
    References refs(batch);
    refs.inspect(run);
    for (const auto& candidate : plan.selected) {
        run.check();
        auto ticket = Ledger(db).ticket(candidate.ticket->id);
        require(ticket.wire == candidate.ticket->wire, "copy_changed");
        auto checked = inspect(p, catalog, ticket, refs);
        require(checked.resume && checked.identity == candidate.identity && checked.bytes == candidate.bytes &&
                    checked.retained == candidate.retained,
                "copy_changed");
        p.authorize_archive(ticket.manifest);
        for (size_t i = 0; i < ticket.manifest.objects.size(); ++i)
            if (!checked.retained.contains(i))
                unlink_member(p, ticket, ticket.manifest.objects[i], candidate.identity.substr(64 * i, 64));
    }
    db.transaction([&] {
        for (const auto& item : plan.selected)
            catalog.mark(*item.ticket, item.identity, true);
    });
    plan.report.set("applied", true);
}
}  // namespace

Value retire_pass(const Policy& p, const std::string& destination, long long after, const std::string& review,
                  const std::string& automatic_grant, std::stop_token stop) {
    const bool automatic = !automatic_grant.empty();
    require(p.archive && p.archive->retire && (!automatic || p.archive->retire->automatic), "retirement_disabled");
    require(after >= 0 && p.destinations.contains(destination), "invalid_destination");
    ArchiveRun run(p, stop);
    p.check_active();
    require_unfenced(p.state);
    auto lease = open_private_file(p.state / ".ghimera-producer", O_RDONLY, 1024);
    require(!::flock(lease.get(), LOCK_EX | LOCK_NB), "archive_busy");
    State db(p.state, false, !automatic && review.empty());
    Ledger(db).check(p);
    Catalog catalog(db);
    ArchiveBatch batch;
    for (const auto& grant : p.grants) {
        if (automatic && automatic_grant != grant.approval.id) continue;
        if (grant.destination != destination || !p.archive->retire->grants.contains(grant.approval.id)) continue;
        auto next = catalog.retirement_batch(grant.approval.sha256, after);
        if (!next.entries.empty() && (batch.entries.empty() || next.seal.first < batch.seal.first))
            batch = std::move(next);
    }
    if (batch.entries.empty()) {
        require(review.empty(), "stale_review");
        return fields({{"schema", "ghimera.retirement-plan/1"},
                       {"after", after},
                       {"destination", destination},
                       {"eligible", 0},
                       {"applied", false},
                       {"reason", "no_eligible_archive"}});
    }
    confirm_archive(run, batch.seal, batch.entries);
    auto selected = plan(run, catalog, batch, after);
    if (automatic || !review.empty()) {
        require(automatic || review == selected.token, "stale_review");
        apply(run, db, catalog, batch, selected);
    }
    return selected.report;
}
}  // namespace ghn::publication
