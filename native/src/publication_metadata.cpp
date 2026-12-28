#include "compat/boards.hpp"
#include "publication_evidence.hpp"

#include <set>

#include "item.hpp"
#include "private_store.hpp"
#include "record_json.hpp"
#include "rx.hpp"

namespace ghn::publication {
using json::Value;
namespace {
constexpr auto format = "ghimera.publication-metadata/1";
using Versions = std::set<std::pair<std::string, long long>>;

void validate(const Manifest& m, const Value& row, Versions& seen) {
    static const Regex day(R"(\A[0-9]{4}-[0-9]{2}-[0-9]{2}\z)");
    require(
        row.is_object() && row.size() == 12 && row.str("schema") == format && row.str("record_source") == m.source &&
            row.str("watch_id") == m.subject && row.str("spec_sha256") == m.revision && identifier(row.str("run_id")) &&
            identifier(row.str("site_id")) && identifier(row.str("terms_decision_id")) &&
            parse_instant(row.str("fetched_at")) && row.has("published_at") && row.find("published_at")->is_string(),
        "metadata_scope");
    const auto date = row.str("published_at"), change = row.str("change"), id = row.str("item_id");
    require(date.empty() || day.search(date) || parse_instant(date), "metadata_date");
    require(change == "new" || change == "changed" || change == "withdrawn", "metadata_change");
    require(!id.empty() && id.size() <= 1024 && id.find_first_of("\r\n") == std::string::npos && row.find("version") &&
                row.find("version")->is_int() && row.integer("version") > 0 &&
                seen.size() < static_cast<size_t>(m.records) && seen.emplace(id, row.integer("version")).second,
            "metadata_identity");
    check_disclosure(row);
}

Value project(const Value& row) {
    static const Regex schema(R"(\A[a-z][a-z0-9-]{0,40}\.external-item/2\z)");
    require(schema.search(row.str("schema")).has_value(), "unsupported_payload");
    check_published_item(row, row.str("schema"));
    auto* watch = row.find("watch");
    require(watch && !row.find("provider_record")->has(compat::boards::origin), "protected_origin_denied");
    const auto& provenance = *row.find("provenance");
    // Only these fields cross the boundary. Unknown provider fields and source locations
    // must never be copied wholesale to a metadata recipient.
    return ai::fields({{"schema", format},
                       {"record_source", row.str("record_source")},
                       {"watch_id", watch->str("watch_id")},
                       {"spec_sha256", watch->str("spec_sha256")},
                       {"run_id", watch->str("run_id")},
                       {"site_id", watch->str("site_id")},
                       {"item_id", row.str("item_id")},
                       {"version", row.integer("version")},
                       {"change", watch->str("change")},
                       {"fetched_at", provenance.str("fetched_at")},
                       {"published_at", row.str("published_at")},
                       {"terms_decision_id", provenance.str("terms_decision_id")}});
}
}  // namespace

void project_metadata(Manifest& m, const Member& input, const Locate& locate, bool stage) {
    require(input.role == "items" && relative_key(input.name) && input.name.ends_with(".items.jsonl.gz"),
            "invalid_batch");
    Versions seen;
    std::string text;
    read_rows(locate(input), input, [&](const Value& item) {
        auto row = project(item);
        validate(m, row, seen);
        text += ai::sorted_json(row) + "\n";
        require(text.size() <= max_manifest, "metadata_limit");
    });
    require(seen.size() == static_cast<size_t>(m.records), "record_count");
    auto gzip = gzip_deterministic(text);
    m.format = format;
    m.source_batch_sha256 = input.sha256;
    m.objects.push_back({"metadata", input.name, sha256_hex(gzip), static_cast<long long>(gzip.size()), {}, 0});
    m.id();
    if (!stage) return;
    const auto path = locate(m.objects.front());
    refuse_symlinks(path);
    make_dirs(path.parent_path(), 0700);
    if (!create_exclusive(path, gzip)) require(bounded_read(path, gzip.size()) == gzip, "metadata_conflict");
}

void verify_metadata_source(const Manifest& m, const Locate& locate) {
    const auto& body = m.objects.front();
    Member batch{"items", body.name, m.source_batch_sha256, 0, {}, 0};
    const auto source = locate(batch);
    refuse_symlinks(source);
    const auto bytes = std::filesystem::file_size(source);
    require(bytes > 0 && bytes <= max_manifest, "batch_limit");
    batch.bytes = static_cast<long long>(bytes);
    auto rebuilt = m;
    rebuilt.objects.clear();
    project_metadata(rebuilt, batch, locate, false);
    require(rebuilt.id() == m.id(), "projection_changed");
}

Counts verify_metadata(const Manifest& m, const Locate& locate) {
    const auto& body = m.objects.front();
    Versions seen;
    long long size = 0;
    read_rows(locate(body), body, [&](const Value& row) {
        validate(m, row, seen);
        size += static_cast<long long>(ai::sorted_json(row).size()) + 1;
        require(size <= max_manifest, "metadata_limit");
    });
    require(seen.size() == static_cast<size_t>(m.records), "record_count");
    return Counts{.records = m.records};
}
}  // namespace ghn::publication
