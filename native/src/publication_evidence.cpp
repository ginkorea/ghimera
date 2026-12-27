#include "publication_evidence.hpp"

#include <charconv>
#include <map>
#include <set>

#include "item.hpp"
#include "media.hpp"
#include "private_store.hpp"
#include "record_json.hpp"
#include "rx.hpp"

namespace ghn::publication {
using json::Value;
namespace fs = std::filesystem;

void check_disclosure(const Value& value) {
    // Do not export credentials embedded in provider metadata or locator URLs.
    static const std::set<std::string> private_fields{
        "authorization", "proxy-authorization", "password",      "cookie",
        "set-cookie",    "access_token",        "refresh_token", "api_key",
        "client_secret", "private_key",         "x-api-key"};
    static const Regex sensitive_url(
        R"((?i)(?:https?://[^\s/?#]+@|[?&](?:x-amz-signature|x-goog-signature|signature|sig|access_token|token|api_key|key)=[^&\s]+|file://))");
    if (value.is_string()) {
        require(!sensitive_url.search(value.as_string()), "private_locator");
    } else if (value.is_array()) {
        for (const auto& member : value.as_array())
            check_disclosure(member);
    } else if (value.is_object()) {
        for (const auto& [name, member] : value.members()) {
            require(!private_fields.contains(ascii_lower(name)), "private_field");
            check_disclosure(member);
        }
    }
}

namespace {
using Members = std::map<std::string, Member>;

struct Feed {
    const Manifest& m;
    const Locate& locate;
    const Members* declared;
    Members linked;
    std::multiset<std::string> bindings;
    std::set<std::pair<std::string, long long>> rows;
    Counts counts;

    Feed(const Manifest& m, const Locate& locate, const Members* declared = nullptr)
        : m(m), locate(locate), declared(declared) {}

    const Member& link(Member part) {
        require(relative_key(part.name), "invalid_member");
        if (auto it = linked.find(part.name); it != linked.end()) {
            const auto& previous = it->second;
            if (part.role == "raw") {
                part.sha256 = previous.sha256;
                part.bytes = previous.bytes;
            }
            require(previous == part, "member_conflict");
            return previous;
        }
        require(linked.size() < 16384, "too_many_members");
        if (part.role == "raw") {
            if (declared) {
                auto it = declared->find(part.name);
                require(it != declared->end(), "missing_original");
                part.bytes = it->second.bytes;
                part.sha256 = it->second.sha256;
            } else {
                part.bytes = fs::file_size(locate(part));
            }
            require(part.bytes > 0 && part.bytes <= max_object && part.original_bytes >= 0 &&
                        part.original_bytes <= max_expanded,
                    "object_length");
            Sha256 sha;
            long long remaining = part.original_bytes;
            const auto transferred = read_gzip(locate(part), part.bytes, remaining, [&](auto chunk) {
                require(sha.update(chunk), "object_digest_failed");
                remaining -= static_cast<long long>(chunk.size());
            });
            require(!remaining && sha.finish() == part.original_sha256, "original_mismatch");
            require(!declared || part.sha256 == transferred, "object_mismatch");
            part.sha256 = transferred;
            ++counts.originals;
        } else {
            require(digest(part.sha256) && part.bytes >= 0 && part.bytes <= max_object, "invalid_member");
            require(sha256_file(open_member(locate(part), part.bytes).get(), part.bytes) == part.sha256,
                    "object_mismatch");
            if (part.role == "media")
                ++counts.media;
            else
                ++counts.originals;
        }
        auto name = part.name;
        return linked.emplace(name, std::move(part)).first->second;
    }

    void original(const Value& row, const Value& watch) {
        const auto& provider = *row.find("provider_record");
        const auto* raw = provider.find("raw");
        const auto* artifact = provider.find("artifact");
        const auto full = m.approval.originals != "digest";
        if (provider.has("ptt_origin")) require(m.approval.protected_data && full, "protected_origin_denied");
        if (artifact) require(full, "container_denied");
        if (!raw || raw->str("key").empty()) {
            require(m.approval.originals != "required" && !artifact && !provider.has("ptt_origin"), "missing_original");
            return;
        }
        if (!full) return;
        const auto name = raw->str("key"), hash = raw->str("sha256");
        require(digest(hash) && hash == watch.str("body_sha256") && relative_key(name) &&
                    ("/" + name).find("/raw/" + m.source + "/") != std::string::npos &&
                    fs::path(name).filename().string().starts_with(hash + ".") && name.ends_with(".gz"),
                "invalid_original");
        const auto& body = link({"raw", name, {}, 0, hash, raw->integer("bytes", -1)});
        if (!artifact) return;
        require(artifact->str("source_sha256") == hash &&
                    artifact->integer("source_bytes", -1) == body.original_bytes && !artifact->str("locator").empty(),
                "invalid_artifact");
        if (artifact->str("schema") != "ghimera.original/1") return;
        std::string text;
        read_gzip(locate(body), body.bytes, 65536, [&](auto chunk) { text.append(chunk); });
        const auto ref = json::parse(text);
        unique_fields(ref);
        require(ref.str("schema") == "ghimera.original/1" && ref.str("sha256") == artifact->str("sha256") &&
                    ref.integer("size", -1) == artifact->integer("size", -2),
                "reference_mismatch");
        const auto object = ref.str("sha256");
        link({"original", "originals/" + object, object, ref.integer("size", -1), {}, 0});
    }

    void item(const Value& row) {
        require(++counts.records <= m.records, "record_count");
        check_published_item(row, m.format);
        check_disclosure(row);
        const auto* watch = row.find("watch");
        require(row.str("record_source") == m.source && watch && watch->str("watch_id") == m.subject &&
                    watch->str("spec_sha256") == m.revision && !watch->str("run_id").empty(),
                "item_scope_mismatch");
        require(rows.emplace(row.str("item_id"), row.integer("version")).second, "duplicate_record");
        original(row, *watch);
        if (const auto* refs = row.find("media_refs")) {
            require(!refs->size() || m.approval.media, "media_disclosure_denied");
            for (const auto& ref : refs->as_array()) {
                if (ref.has("sha256")) {
                    const auto sha = ref.str("sha256");
                    require(digest(sha) && media_blob_key(sha) == ref.str("key"), "invalid_media");
                    link({"media", ref.str("key"), sha, ref.integer("bytes", -1), {}, 0});
                }
                auto expected = expected_binding(row, ref);
                if (expected.is_null()) continue;
                expected.set("schema", m.format.substr(0, m.format.find('.')) + ".media-binding/1");
                require(bindings.size() < 100000, "too_many_bindings");
                bindings.insert(ai::content_digest_of(expected));
            }
        }
    }

    void read() {
        const auto& batch = m.objects.front();
        require(batch.role == "items" && relative_key(batch.name) && batch.name.ends_with(".items.jsonl.gz"),
                "invalid_batch");
        read_rows(locate(batch), batch, [&](const auto& row) { item(row); });
        require(counts.records == m.records, "record_count");
        for (const auto& file : m.objects) {
            if (file.role != "bindings") continue;
            require(file.name.starts_with("media/v1/unresolved/") && file.name.ends_with("/" + file.sha256 + ".jsonl"),
                    "invalid_binding_key");
            long long positions = 0;
            read_rows(locate(file), file, [&](const auto& binding) {
                const auto it = bindings.find(ai::content_digest_of(binding));
                require(it != bindings.end(), "binding_mismatch");
                bindings.erase(it);
                ++positions;
            });
            require(positions > 0 && positions <= 1000, "invalid_bindings");
            counts.bindings += positions;
        }
        require(bindings.empty(), "missing_bindings");
    }
};
}  // namespace

void inventory(Manifest& m, const Value& key, const Locate& locate, bool stage) {
    require(m.objects.empty() && key.is_object(), "invalid_batch");
    if (m.format.empty()) m.format = item_schema();
    m.records = key.integer("items");
    require(m.records > 0 && m.records <= 100000, "record_count");
    Member input{"items", key.str("key"), key.str("sha256"), key.integer("bytes", -1), {}, 0};
    if (m.approval.originals == "metadata") return project_metadata(m, input, locate, stage);
    m.objects.push_back(std::move(input));
    if (const auto* parts = key.find("media_manifests")) {
        for (const auto& part : parts->as_array()) {
            Member member{"bindings", part.str("key"), part.str("sha256"), 0, {}, 0};
            require(relative_key(member.name) && member.name.starts_with("media/v1/unresolved/"),
                    "invalid_binding_key");
            member.bytes = fs::file_size(locate(member));
            m.objects.push_back(std::move(member));
        }
    }
    Feed feed(m, locate);
    feed.read();
    for (auto& [_, member] : feed.linked)
        m.objects.push_back(std::move(member));
    m.id();
}

Counts verify(const Manifest& m, const Locate& locate) {
    m.id();
    if (m.mode == "research") return verify_research(m, locate);
    if (m.approval.originals == "metadata") return verify_metadata(m, locate);
    Members expected;
    for (const auto& part : m.objects)
        if (part.role != "items" && part.role != "bindings") expected.emplace(part.name, part);
    Feed feed(m, locate, &expected);
    feed.read();
    require(feed.linked == expected, "object_inventory_mismatch");
    return feed.counts;
}

Locate published(const fs::path& root) {
    return [root](const Member& member) { return root / object_key(member.sha256); };
}

Value verify_stream(const fs::path& root, long long after, long long through, const std::string& anchor) {
    require(anchor.empty() || (after > 0 && digest(anchor)), "invalid_anchor");
    require(after >= 0 && (through == 0 || through > after), "invalid_window");
    refuse_symlinks(root / "complete");
    if (!through) {
        for (const auto& file : fs::directory_iterator(root / "complete")) {
            const auto name = file.path().filename().string();
            if (name.starts_with(".ghimera-object-")) continue;
            long long number = 0;
            require(name.size() == 25 && name.ends_with(".json") &&
                        std::from_chars(name.data(), name.data() + 20, number).ec == std::errc{} &&
                        completion_key(number) == "complete/" + name,
                    "invalid_completion");
            through = std::max(through, number);
        }
    }
    require(through >= after && through > 0, "invalid_window");
    const auto locate = published(root);
    require(through - after <= 100000, "reduce_verification_window");
    std::set<std::string> deliveries;
    std::string producer = root.parent_path().filename(), destination = root.filename(), last;
    const auto owner = bounded_read(root / "producer.json", 1024);
    if (after) {
        const auto previous = bounded_read(root / completion_key(after), max_manifest);
        const auto m = Manifest::parse(previous);
        require(m.producer == producer && m.destination == destination && m.sequence == after && m.owner() == owner,
                "stream_mismatch");
        last = sha256_hex(previous);
        require(anchor.empty() || last == anchor, "anchor_mismatch");
    }
    Counts total;
    for (long long index = after; index < through;) {
        const auto file = root / completion_key(++index);
        require(fs::exists(file), "sequence_gap");
        const auto bytes = bounded_read(file, max_manifest);
        const auto m = Manifest::parse(bytes);
        require(deliveries.insert(m.id()).second, "duplicate_delivery");
        require(m.producer == producer && m.destination == destination && m.sequence == index && m.owner() == owner,
                "stream_mismatch");
        require(m.previous_manifest_sha256 == last, "broken_manifest_chain");
        auto n = verify(m, locate);
        total.records += n.records;
        total.originals += n.originals;
        total.media += n.media;
        total.bindings += n.bindings;
        total.citations += n.citations;
        total.relationships += n.relationships;
        last = sha256_hex(bytes);
    }
    return ai::fields({{"schema", "ghimera.publication-verification/1"},
                       {"producer", producer},
                       {"destination", destination},
                       {"installation_sha256", json::parse(owner).str("installation_sha256")},
                       {"after", after},
                       {"through", through},
                       {"deliveries", through - after},
                       {"records", total.records},
                       {"originals", total.originals},
                       {"media", total.media},
                       {"bindings", total.bindings},
                       {"citations", total.citations},
                       {"relationships", total.relationships},
                       {"last_manifest_sha256", last}});
}
}  // namespace ghn::publication
