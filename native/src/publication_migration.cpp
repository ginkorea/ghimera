#include "publication_migration.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <set>

#include "collector_lease.hpp"
#include "item.hpp"
#include "private_store.hpp"
#include "publication_worker.hpp"
#include "record_json.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;

namespace {
struct Source {
    long long runs = 0, queued = 0, unshipped = 0, verified = 0, unresolved = 0, pending = 0;
    long long receipts = 0, watch_files = 0, awaiting_archive = 0;
    Value value() const {
        return fields({{"pending_watch_runs", runs},
                       {"queued_records", queued},
                       {"unshipped_batches", unshipped},
                       {"verified_deliveries", verified},
                       {"uncertain", unresolved},
                       {"publication_pending", pending},
                       {"receipts", receipts},
                       {"verified_in_live_spool", awaiting_archive},
                       {"watch_files", watch_files}});
    }
};

struct Change {
    Member batch;
    std::optional<Manifest> adoption;
};

std::string fingerprint(const fs::path& path, long long bytes) {
    return read_member(path, bytes, [](auto) {});
}

void directories(const fs::path& out, const fs::path& prior) {
    if (out.empty()) return;
    refuse_symlinks(out);
    if (prior.empty()) return;
    refuse_symlinks(prior);
    require(fs::is_directory(prior), "prior_destination_unavailable");
    for (const auto& path : {fs::weakly_canonical(out).lexically_relative(fs::canonical(prior)),
                             fs::canonical(prior).lexically_relative(fs::weakly_canonical(out))})
        require(!path.empty() && *path.begin() == "..", "prior_destination_overlaps_spool");
}

bool independently_stored(const fs::path& local, const fs::path& remote, const Member& batch) {
    refuse_symlinks(remote);
    if (!fs::exists(fs::symlink_status(remote))) return false;
    require(!fs::equivalent(local, remote) && fingerprint(remote, batch.bytes) == batch.sha256,
            "prior_destination_conflict");
    return true;
}

struct Inventory {
    Inventory(const fs::path& spool, const fs::path& old_root, const Policy* config, std::string selected)
        : out(spool), prior(old_root), policy(config), source(std::move(selected)) {}
    const fs::path& out;
    const fs::path& prior;
    const Policy* policy;
    std::string source;
    std::map<std::string, Source> counts;
    std::map<std::string, std::pair<std::string, bool>> portable;
    std::vector<Change> plan;
    std::set<std::string> seen;
    bool cutover() const { return !source.empty(); }

    void receipts(Ledger& ledger) {
        for (const auto& [name, total] : ledger.pending_runs())
            if (source.empty() || name == source) counts[name].runs = total;
        for (const auto& [name, total] : ledger.local_queues())
            if (source.empty() || name == source) counts[name].queued = total;
        ledger.each(
            [&](const Ticket& ticket) {
                const auto& m = ticket.manifest;
                if (cutover() && (m.mode == "mission" || m.mode == "research")) return;
                auto& report = counts[m.source];
                ++report.receipts;
                bool verified = false;
                if (ticket.status == "queued")
                    ++report.pending;
                else if (ticket.status != "verified" || !policy)
                    ++report.unresolved;
                else {
                    try {
                        check_receipt(*policy, ticket);
                        verified = true;
                        ++report.verified;
                    } catch (const std::exception&) {
                        ++report.unresolved;
                    }
                }
                if (m.mode == "standing" || m.mode == "request") {
                    const auto& batch = m.objects.front();
                    require(
                        portable.size() < 1000000 &&
                            portable
                                .emplace(batch.name,
                                         std::pair{m.source_batch_sha256.empty() ? batch.sha256 : m.source_batch_sha256,
                                                   verified})
                                .second,
                        "conflicting_publication");
                }
            },
            source);
    }

    void batch(const fs::path& local, std::string name, bool archived) {
        const auto source_dir = fs::path(name).parent_path().parent_path().parent_path().parent_path();
        const std::string origin = source_dir.filename();
        if (cutover() && source != origin) return;
        auto& report = counts[identifier(origin) ? origin : "unknown"];
        try {
            require(relative_key(name) && identifier(origin) && seen.size() < 1000000 && seen.insert(name).second,
                    "ambiguous_batch");
            auto bytes = fs::file_size(local);
            require(bytes > 0 && bytes <= max_object, "invalid_batch");
            Member member{"items", name, {}, static_cast<long long>(bytes), {}, 0};
            member.sha256 = fingerprint(local, member.bytes);
            if (const auto found = portable.find(name); found != portable.end()) {
                require(found->second.first == member.sha256, "local_substitution");
                if (found->second.second && !archived) {
                    ++report.awaiting_archive;
                    if (cutover()) plan.push_back({member, {}});
                }
                return;
            }
            auto target = prior;
            long long items = 0;
            std::optional<Manifest> m;
            std::map<std::string, std::pair<std::string, long long>> originals;
            bool complex = false;
            read_rows(local, member, [&](const Value& row) {
                require(++items <= 100000 && row.str("record_source") == origin, "batch_source_mismatch");
                check_published_item(row, row.str("schema"));
                const auto* watch = row.find("watch");
                require(watch, "missing_watch");
                if (cutover()) {
                    auto subject = watch->str("watch_id");
                    auto grant = policy->select(subject.starts_with("req-") ? "request" : "standing", origin, subject,
                                                watch->str("spec_sha256"));
                    require(grant && (!m || grant->approval.sha256 == m->approval.sha256), "legacy_approval_required");
                    if (!m) {
                        const auto& recipient = policy->authorize(*grant);
                        require(!recipient.directory.empty(), "legacy_readback_required");
                        target = fs::path(recipient.directory) / recipient.prefix;
                        require(fs::is_directory(target), "prior_destination_unavailable");
                        m = std::move(grant);
                        m->format = row.str("schema");
                    }
                }
                const auto* provider = row.find("provider_record");
                if (provider && provider->has("raw")) {
                    const auto& raw = *provider->find("raw");
                    const auto key = raw.str("key");
                    require(digest(raw.str("sha256")) && raw.integer("bytes", -1) >= 0 &&
                                raw.integer("bytes") <= max_expanded &&
                                (key.empty() ||
                                 (relative_key(key) && ("/" + key).find("/raw/" + origin + "/") != std::string::npos)),
                            "invalid_original");
                    auto ref = std::pair{raw.str("sha256"), raw.integer("bytes")};
                    require(key.empty() || originals.emplace(key, ref).first->second == ref, "ambiguous_original");
                }
                complex |= (row.has("media_refs") && row.find("media_refs")->size()) ||
                           (provider && provider->has("artifact") &&
                            provider->find("artifact")->str("schema") == "ghimera.original/1");
            });
            require(items > 0, "empty_batch");
            if (!target.empty() && independently_stored(local, target / name, member)) {
                require(!complex, "legacy_bindings_need_review");
                for (const auto& [key, expected] : originals) {
                    auto path = target / key;
                    auto length = fs::file_size(path);
                    require(length <= max_object, "invalid_original");
                    Sha256 sha;
                    long long size = 0;
                    read_gzip(path, length, expected.second, [&](auto chunk) {
                        size += chunk.size();
                        require(sha.update(chunk), "digest_failure");
                    });
                    require(expected.first == sha.finish() && size == expected.second, "prior_original_mismatch");
                }
                ++report.verified;
                if (!archived) {
                    ++report.awaiting_archive;
                    if (cutover()) plan.push_back({member, {}});
                }
                return;
            }
            require(!archived, "unverified_prior_delivery");
            if (cutover()) {
                require(m && !complex &&
                            std::find(person_sources().begin(), person_sources().end(), origin) ==
                                person_sources().end(),
                        "legacy_grant_review");
                auto key =
                    fields({{"key", name}, {"items", items}, {"bytes", member.bytes}, {"sha256", member.sha256}});
                inventory(*m, key, policy->local(*m), false);
                plan.push_back({member, std::move(m)});
            }
            ++report.unshipped;
        } catch (const std::exception&) {
            ++report.unresolved;
        }
    }

    void files() {
        if (out.empty() || !fs::exists(out)) return;
        for (const auto& entry : fs::recursive_directory_iterator(out)) {
            if (entry.is_symlink()) throw Refusal("spool_symlink");
            if (!entry.is_regular_file()) continue;
            auto name = entry.path().lexically_relative(out).string();
            if (!name.ends_with(".items.jsonl.gz")) continue;
            bool archived = name.starts_with(".shipped/");
            if (archived) name.erase(0, 9);
            batch(entry.path(), std::move(name), archived);
        }
    }

    void watch_files(const fs::path& folder) {
        if (folder.empty() || !fs::exists(folder)) return;
        refuse_symlinks(folder);
        for (const auto& entry : fs::recursive_directory_iterator(folder)) {
            require(!entry.is_symlink(), "spool_symlink");
            if (!entry.is_regular_file()) continue;
            auto key = entry.path().lexically_relative(folder);
            auto file_name = key.string();
            if (file_name.ends_with(".items.jsonl")) {
                auto stem = file_name.substr(0, file_name.size() - std::string(".items.jsonl").size());
                if (!fs::is_regular_file(folder / (stem + ".receipt.json"))) ++counts[key.begin()->string()].unresolved;
            }
            if (!file_name.ends_with(".receipt.json")) continue;
            const auto name = key.begin()->string();
            auto& report = counts[identifier(name) ? name : "unknown"];
            try {
                auto receipt = json::parse(bounded_read(entry.path(), max_manifest));
                require(receipt.str("record_source") == name && receipt.str("schema") == "ghimera.watch-run/1",
                        "invalid_watch_receipt");
                ++report.watch_files;
                auto prefix = key.string();
                prefix.resize(prefix.size() - std::string(".receipt.json").size());
                auto item = prefix + ".items.jsonl";
                unique_fields(receipt);
                require((receipt.str("items_file").empty() && !fs::exists(folder / item)) ||
                            receipt.str("items_file") == item,
                        "watch_file_mismatch");
                require(key.filename() == receipt.str("watch_id") + "." + receipt.str("run_id") + ".receipt.json" &&
                            digest(receipt.str("spec_sha256")),
                        "invalid_watch_receipt");
                bool complete = !prior.empty();
                for (const auto& file : {key.string(), item}) {
                    if (file == item && receipt.str("items_file").empty()) continue;
                    const auto path = folder / file;
                    auto size = static_cast<long long>(fs::file_size(path));
                    require(size >= 0 && size <= max_object, "watch_file_size");
                    Member member{"", file, fingerprint(path, size), size, {}, 0};
                    if (file == item) {
                        long long rows = 0;
                        read_rows(path, member, [&](const Value& row) {
                            require(row.str("schema") == "ghimera.watch-item/1" && row.str("record_source") == name &&
                                        row.str("watch_id") == receipt.str("watch_id") &&
                                        row.str("spec_sha256") == receipt.str("spec_sha256") &&
                                        row.integer("version") > 0,
                                    "invalid_watch_item");
                            ++rows;
                        });
                        require(rows > 0, "empty_watch_file");
                    }
                    if (complete) complete = independently_stored(path, prior / file, member);
                }
                if (complete)
                    ++report.verified;
                else
                    ++report.unresolved;
            } catch (const std::exception&) {
                ++report.unresolved;
            }
        }
    }

    Value report() const {
        auto sources = Value::object();
        bool ready = out.empty() || fs::is_directory(out);
        for (const auto& [key, row] : counts) {
            sources.set(key, row.value());
            ready &=
                !row.unresolved && !row.runs && !row.queued && !row.pending && !row.unshipped && !row.awaiting_archive;
        }
        return fields({{"schema", "ghimera.publication-preview/1"}, {"ready_to_switch", ready}, {"sources", sources}});
    }
};
}  // namespace

Value preview(Ledger& ledger, const fs::path& out, const fs::path& prior, const Policy* p, const fs::path& watches) {
    directories(out, prior);
    directories(watches, prior);
    Inventory scan{out, prior, p, {}};
    scan.receipts(ledger);
    scan.files();
    scan.watch_files(watches);
    auto report = scan.report();
    if ((out.empty() && watches.empty()) || (!watches.empty() && !fs::is_directory(watches)))
        report.set("ready_to_switch", false);
    return report;
}

Value transfer(const Policy& p, const std::string& source, const std::string& review) {
    require(identifier(source), "invalid_source");
    p.check_active();
    CollectorLease collector;
    collector.acquire(p.state, false);
    Descriptor publisher(::open(p.state.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    require(publisher && !::flock(publisher.get(), LOCK_EX | LOCK_NB), "publisher_busy");
    require(fs::is_regular_file(p.state / "watch-state.sqlite3"), "missing_queue");
    State state(p.state, false, review.empty());
    Ledger ledger(state);
    ledger.check(p);
    fs::path prior;
    Inventory scan{p.out, prior, &p, source};
    scan.receipts(ledger);
    scan.files();
    auto report = scan.report();
    auto& count = scan.counts[source];
    bool applicable = !count.runs && !count.queued && !count.unresolved && !count.pending;
    std::sort(scan.plan.begin(), scan.plan.end(),
              [](const Change& a, const Change& b) { return a.batch.name < b.batch.name; });
    Sha256 hash;
    long long adopting = 0;
    auto backlog = ledger.pending(p.limits);
    applicable &= backlog.deliveries <= p.limits.deliveries && backlog.bytes <= p.limits.bytes;
    for (const auto& change : scan.plan) {
        const auto key = change.adoption ? change.adoption->id() : "archive";
        require(hash.update(sha256_hex(change.batch.name) + change.batch.sha256 + key), "digest_failure");
        if (change.adoption) {
            ++adopting;
            auto m = *change.adoption;
            m.sequence = 9223372036854775807LL;
            m.previous_manifest_sha256 = std::string(64, '0');
            const auto bytes = m.transferred() + static_cast<long long>(m.bytes().size());
            applicable &= !backlog.full(p.limits, m.destination, bytes);
            backlog.add(m.destination, bytes);
        }
    }
    report.set("source", source);
    report.set("admit", adopting);
    report.set("archive", static_cast<long long>(scan.plan.size()) - adopting);
    report.set("applicable", applicable);
    report.set("inventory_sha256", hash.finish());
    report.set("installation_sha256", sha256_hex(p.installation()));
    auto seal = ai::content_digest_of(report);
    report.set("review_sha256", seal);
    report.set("applied", false);
    if (review.empty()) return report;
    require(applicable && seal == review, "transfer_review_required");
    for (const auto& change : scan.plan) {
        if (!change.adoption || change.adoption->approval.originals != "metadata") continue;
        auto projected = *change.adoption;
        projected.objects.clear();
        project_metadata(projected, change.batch, p.local(projected), true);
        require(projected.id() == change.adoption->id(), "changed_batch");
    }
    state.transaction([&] {
        for (auto& change : scan.plan)
            if (change.adoption) ledger.enqueue(*change.adoption, p);
        state.control_set("publication-transfer", source, seal);
    });
    for (const auto& change : scan.plan) {
        if (change.adoption) continue;
        auto from = p.out / change.batch.name, to = p.out / ".shipped" / change.batch.name;
        refuse_symlinks(to);
        make_dirs(to.parent_path(), 0700);
        require(fingerprint(from, change.batch.bytes) == change.batch.sha256 &&
                    !::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE),
                "archive_conflict");
        sync_directory(to.parent_path());
        sync_directory(from.parent_path());
    }
    report.set("applied", true);
    return report;
}
}  // namespace ghn::publication
