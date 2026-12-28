#include "publication_archive.hpp"

#include <sys/stat.h>

#include "gzip_stream.hpp"
#include "private_store.hpp"
#include "publication_recipient.hpp"
#include "publication_worker.hpp"
#include "record_json.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;
namespace {
using ai::fields;
using json::Value;

std::string inflate_records(const Member& primary, const std::string& bytes, long long limit) {
    require(limit > 0 && static_cast<long long>(bytes.size()) == primary.bytes && sha256_hex(bytes) == primary.sha256,
            "archive_source_mismatch");
    std::string text;
    try {
        GzipReader reader(limit);
        reader.accept(bytes, [&](auto data) { text.append(data); });
        reader.finish();
    } catch (const GzipError& e) {
        throw Refusal(e.what());
    }
    if (primary.role == "result") {
        require(static_cast<long long>(text.size()) < limit, "archive_expansion_limit");
        text.push_back('\n');
    }
    return text;
}

std::vector<RowGroup> decode(const Seal& seal, const std::string& table, const std::vector<Ticket>& entries) {
    require(entries.size() == seal.manifests.size() && static_cast<long long>(table.size()) == seal.bytes &&
                sha256_hex(table) == seal.sha256,
            "archive_table_mismatch");
    std::vector<RowGroup> groups;
    std::set<std::string> ids;
    long long rows = 0;
    for (const auto& entry : entries) {
        seal.check(entry, groups.size());
        require(ids.insert(entry.id).second, "duplicate_delivery");
        const auto& m = entry.manifest;
        groups.push_back({entry.id, m.sequence, m.records, {}});
        rows += m.records;
    }
    require(rows == seal.rows, "archive_row_mismatch");
    decode_rows(seal.encoding, table, seal.expanded, groups);
    return groups;
}

// Prefer reconstruction from the column store. A different historical
// compressor can require the original v1 gzip to reproduce a wire receipt.
template <class Original> std::string reconstruct(const RowGroup& group, const Member& part, Original original) {
    const auto gzip =
        gzip_deterministic(part.role == "result" ? group.jsonl.substr(0, group.jsonl.size() - 1) : group.jsonl);
    if (static_cast<long long>(gzip.size()) == part.bytes && sha256_hex(gzip) == part.sha256) return gzip;
    require(part.bytes <= archive_max_bytes, "archive_source_limit");
    auto source = original();
    require(inflate_records(part, source, archive_max_bytes) == group.jsonl, "archive_reconstruction_mismatch");
    return source;
}

void restore_text(const fs::path& folder, const Ticket& t, const std::string& key, const std::string& bytes) {
    restore_member(folder, t, key, sha256_hex(bytes), bytes.size(), [&](const Block& write) { write(bytes); });
}

void restore_one(const fs::path& folder, const Locate& locate, const Ticket& entry, const std::string& primary) {
    const auto& m = entry.manifest;
    const auto& body = m.objects.front();
    restore_text(folder, entry, object_key(body.sha256), primary);
    for (size_t i = 1; i < m.objects.size(); ++i) {
        const auto& part = m.objects[i];
        restore_member(folder, entry, object_key(part.sha256), part.sha256, part.bytes, [&](const Block& write) {
            require(read_member(locate(part), part.bytes, write) == part.sha256, "archive_source_mismatch");
        });
    }
    verify(m, published(folder));
    restore_text(folder, entry, completion_key(m.sequence), entry.wire);
}

void check_limits(const Policy& p, const std::vector<Ticket>& entries) {
    require(p.archive && !entries.empty() && entries.size() <= static_cast<size_t>(p.archive->max_entries),
            "archive_entry_limit");
    auto rows = p.archive->max_rows;
    auto limit = p.archive->max_read_bytes;
    size_t manifest_bytes = 0;
    for (const auto& t : entries) {
        p.authorize_archive(t.manifest);
        require(t.status == "verified" && t.published_at > 0 && t.verified_at > 0, "unconfirmed_delivery");
        require(t.manifest.objects.front().bytes <= p.archive->max_file_bytes, "archive_source_limit");
        rows -= t.manifest.records;
        manifest_bytes += t.wire.size();
        // Verification, packing and independent replacement readback.
        limit -= 3 * (t.manifest.transferred() + static_cast<long long>(t.wire.size() + t.manifest.owner().size()));
        require(limit >= 0 && manifest_bytes <= max_manifest, "archive_read_limit");
        require(rows >= 0, "archive_row_limit");
    }
}
}  // namespace

Packed pack_archive(const Policy& p, const std::vector<Ticket>& entries) {
    check_limits(p, entries);
    const auto& first = entries.front().manifest;
    Packed packed;
    auto& seal = packed.seal;
    seal.encoding = p.archive->encoding;
    seal.producer = first.producer;
    seal.destination = first.destination;
    seal.installation = first.installation_sha256;
    seal.approval = first.approval.sha256;
    seal.format = first.format;
    seal.first = first.sequence;
    std::vector<RowGroup> groups;
    for (const auto& entry : entries) {
        const auto& m = entry.manifest;
        const auto& body = m.objects.front();
        seal.manifests.push_back(sha256_hex(entry.wire));
        seal.check(entry, groups.size());
        check_receipt(p, entry);
        auto bytes = p.archive->input == "direct" ? bounded_read(p.local(m)(body), body.bytes)
                                                  : recipient_bytes(p, entry, object_key(body.sha256), body.bytes);
        auto text = inflate_records(body, bytes, p.archive->max_file_bytes - seal.expanded);
        seal.expanded += text.size();
        seal.rows += m.records;
        groups.push_back({entry.id, m.sequence, m.records, std::move(text)});
    }
    packed.table = encode_rows(seal.encoding, groups);
    seal.bytes = packed.table.size();
    seal.sha256 = sha256_hex(packed.table);
    require(seal.bytes <= p.archive->max_file_bytes, "archive_file_limit");
    require(decode(seal, packed.table, entries) == groups, "archive_round_trip_mismatch");
    return packed;
}

void confirm_archive(const Policy& p, const Seal& seal, const std::vector<Ticket>& entries) {
    check_limits(p, entries);
    require(p.archive->encoding == seal.encoding && seal.bytes <= p.archive->max_file_bytes &&
                seal.expanded <= p.archive->max_file_bytes,
            "archive_policy_changed");
    const auto& first = entries.front();
    const auto wire = recipient_bytes(p, first, seal_key(seal.id()), 65536);
    require(wire == seal.wire(), "archive_digest_mismatch");
    const auto groups = decode(seal, recipient_bytes(p, first, seal.table_key(), seal.bytes), entries);
    for (size_t n = 0; n < groups.size(); ++n) {
        const auto& t = entries[n];
        const auto& primary = t.manifest.objects.front();
        reconstruct(groups[n], primary,
                    [&] { return recipient_bytes(p, t, object_key(primary.sha256), primary.bytes); });
        check_receipt(p, t);
        p.authorize_archive(t.manifest);
    }
}

Value read_archive(const fs::path& stream, const std::string& trusted, const fs::path& restore) {
    const auto seal = Seal::parse(bounded_read(stream / seal_key(trusted), 65536), trusted);
    const auto owner = bounded_read(stream / "producer.json", 1024);
    std::vector<Ticket> entries;
    long long remaining = max_manifest;
    for (const auto& hash : seal.manifests) {
        Ticket entry;
        entry.wire = bounded_read(stream / completion_key(seal.first + entries.size()), remaining);
        remaining -= entry.wire.size();
        require(sha256_hex(entry.wire) == hash, "archive_receipt_mismatch");
        entry.manifest = Manifest::parse(entry.wire);
        entry.id = entry.manifest.id();
        require(entry.manifest.owner() == owner, "archive_owner_mismatch");
        entries.push_back(std::move(entry));
    }
    auto groups = decode(seal, bounded_read(stream / seal.table_key(), seal.bytes), entries);
    auto locate = published(stream);
    Counts total;
    if (!restore.empty()) {
        require(restore.filename() == seal.destination && restore.parent_path().filename() == seal.producer,
                "restore_path_must_end_in_producer_and_destination");
        refuse_symlinks(restore);
        check_private_directory(restore.parent_path());
        if (!fs::exists(restore)) {
            require(!::mkdir(restore.c_str(), 0700), "restore_unavailable");
            sync_directory(restore.parent_path());
        }
        require(!fs::equivalent(restore, stream), "restore_over_source");
        check_private_directory(restore);
        if (!fs::is_empty(restore))
            require(bounded_read(restore / "producer.json", 1024) == owner, "restore_owner_mismatch");
        restore_text(restore, entries.front(), "producer.json", owner);
    }
    for (size_t n = 0; n < entries.size(); ++n) {
        const auto& entry = entries[n];
        const auto& m = entry.manifest;
        const auto& body = m.objects.front();
        auto bytes = reconstruct(groups[n], body, [&] { return bounded_read(locate(body), body.bytes); });
        if (!restore.empty()) {
            const auto primary = locate(body);
            if (fs::exists(fs::symlink_status(primary)))
                require(sha256_file(open_member(primary, body.bytes).get(), body.bytes) == body.sha256,
                        "archive_source_mismatch");
            restore_one(restore, locate, entry, bytes);
        }
        auto checked = verify(m, restore.empty() ? locate : published(restore));
        total.records += checked.records;
        total.originals += checked.originals;
        total.citations += checked.citations;
        total.relationships += checked.relationships;
        total.media += checked.media;
        total.bindings += checked.bindings;
    }
    require(total.records == seal.rows, "archive_row_mismatch");
    return fields({{"schema", "ghimera.archive-verification/1"},
                   {"producer", seal.producer},
                   {"destination", seal.destination},
                   {"encoding", seal.encoding},
                   {"archive_sha256", trusted},
                   {"first", seal.first},
                   {"through", entries.back().manifest.sequence},
                   {"records", total.records},
                   {"originals", total.originals},
                   {"media", total.media},
                   {"bindings", total.bindings},
                   {"citations", total.citations},
                   {"relationships", total.relationships},
                   {"restored", !restore.empty()}});
}
}  // namespace ghn::publication
