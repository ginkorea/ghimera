#include "publication_archive.hpp"

#include <limits>
#include <set>

#include "record_json.hpp"
#include "rx.hpp"

namespace ghn::publication {
using ai::fields;

std::string seal_key(const std::string& id) {
    require(digest(id), "invalid_archive_digest");
    return "archive/v1/complete/" + id + ".json";
}

std::string Seal::table_key() const {
    require(digest(sha256) && (encoding == "parquet-zstd" || encoding == "jsonl-zstd"), "invalid_archive_table");
    return "archive/v1/tables/" + sha256 + (encoding == "parquet-zstd" ? ".parquet" : ".jsonl.zst");
}

std::string Seal::wire() const {
    static const Regex items(R"(\A[a-z][a-z0-9-]{0,40}\.external-item/2\z)");
    require(identifier(producer) && identifier(destination) && digest(installation) && digest(approval) &&
                (items.search(format) || format == "ghimera.publication-metadata/1" ||
                 format == "ghimera.research-evidence/1") &&
                first > 0 && first <= std::numeric_limits<long long>::max() - archive_max_entries,
            "invalid_archive_identity");
    require(!manifests.empty() && manifests.size() <= archive_max_entries && bytes > 0 && bytes <= archive_max_bytes &&
                expanded > 0 && expanded <= archive_max_bytes && rows > 0 && rows <= archive_max_rows,
            "invalid_archive_size");
    auto commits = json::Value::array();
    std::set<std::string> seen;
    for (const auto& sha : manifests) {
        require(digest(sha) && seen.insert(sha).second, "invalid_archive_receipt");
        commits.push(sha);
    }
    return ai::sorted_json(fields({{"schema", "ghimera.archive/1"},
                                   {"encoding", encoding},
                                   {"producer", producer},
                                   {"destination", destination},
                                   {"installation_sha256", installation},
                                   {"approval_sha256", approval},
                                   {"format", format},
                                   {"first", first},
                                   {"manifest_sha256", std::move(commits)},
                                   {"rows", rows},
                                   {"key", table_key()},
                                   {"bytes", bytes},
                                   {"expanded_bytes", expanded},
                                   {"sha256", sha256}})) +
           "\n";
}

std::string Seal::id() const {
    return sha256_hex(wire());
}

Seal Seal::parse(const std::string& wire, const std::string& trusted) {
    require(wire.size() <= 65536 && digest(trusted) && sha256_hex(wire) == trusted, "archive_digest_mismatch");
    auto v = json::parse(wire);
    unique_fields(v);
    require(v.str("schema") == "ghimera.archive/1", "archive_schema_mismatch");
    Seal s;
    s.producer = v.str("producer");
    s.destination = v.str("destination");
    s.installation = v.str("installation_sha256");
    s.approval = v.str("approval_sha256");
    s.encoding = v.str("encoding");
    s.format = v.str("format");
    s.sha256 = v.str("sha256");
    s.first = v.integer("first");
    s.rows = v.integer("rows");
    s.bytes = v.integer("bytes");
    s.expanded = v.integer("expanded_bytes");
    auto* manifests = v.find("manifest_sha256");
    require(manifests && manifests->is_array(), "invalid_archive_receipt");
    for (const auto& entry : manifests->as_array())
        s.manifests.push_back(entry.as_string());
    require(s.wire() == wire, "archive_seal_mismatch");
    return s;
}

void Seal::check(const Ticket& ticket, size_t index) const {
    const auto& m = ticket.manifest;
    require(index < manifests.size() && manifests[index] == sha256_hex(ticket.wire) &&
                m.sequence == first + static_cast<long long>(index) && m.producer == producer &&
                m.installation_sha256 == installation && m.destination == destination && m.format == format &&
                m.approval.sha256 == approval && m.id() == ticket.id && m.bytes() == ticket.wire &&
                (!index || m.previous_manifest_sha256 == manifests[index - 1]),
            "archive_scope_mismatch");
}
}  // namespace ghn::publication
