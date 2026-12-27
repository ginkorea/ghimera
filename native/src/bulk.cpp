#include "artifact_reader.hpp"
#include "artifact_cache.hpp"
#include "csv_rows.hpp"
#include "record_json.hpp"
#include "util.hpp"
#include "state.hpp"
#include <map>
#include <limits>
#include <utility>

namespace ghn::artifacts {
namespace {
using ai::fields;
// Only private single-file imports can advance independently of a live
// watch. Preserve prior key digests so a conflict across a restart still fails.
class ImportCursor {
    Session& s;
    std::string kind, digest, chain;
    Value keys = Value::array();
    long long batches = 0;

public:
    ImportCursor(Session& session, const File& file) : s(session), digest(file.raw.sha256) {
        if (s.settings.str("format") == "jsonl" && s.isolated_batch() && s.visit.private_mission())
            kind =
                "artifact-import:" + sha256_hex(s.visit.spec.digest + "\n" + s.visit.spec.watch_id + "\n" + s.seed.url);
    }
    void resume(std::string_view& input, long long& line, long long& count, std::map<std::string, std::string>& seen) {
        if (kind.empty()) return;
        auto& state = s.visit.state;
        auto saved = state.control_get(kind, "cursor");
        if (!saved) return;
        auto cursor = parse_json(*saved);
        if (cursor.str("source") != digest) {
            state.control_clear(kind);
            s.visit.count("artifact_import_changed");
            return;
        }
        batches = cursor.integer("batches");
        line = cursor.integer("line");
        count = cursor.integer("count");
        const auto offset = cursor.integer("offset");
        ensure(batches > 0 && batches <= count && count <= s.settings.integer("max_objects") && line >= count &&
                   offset > 0 && static_cast<size_t>(offset) <= input.size() &&
                   (static_cast<size_t>(offset) == input.size() || input[offset - 1] == '\n'),
               "export_checkpoint_invalid");
        for (long long i = 0; i < batches; ++i) {
            auto data = state.control_get(kind, std::to_string(i));
            ensure(data.has_value(), "export_checkpoint_invalid");
            chain = sha256_hex(chain + *data);
            auto group = parse_json(*data);
            ensure(group.is_array() && group.size() <= 64, "export_checkpoint_invalid");
            for (const auto& pair : group.as_array()) {
                ensure(pair.is_array() && pair.size() == 2 && pair.as_array()[0].is_string() &&
                           pair.as_array()[1].is_string() &&
                           seen.emplace(pair.as_array()[0].as_string(), pair.as_array()[1].as_string()).second,
                       "export_checkpoint_invalid");
            }
        }
        ensure(static_cast<long long>(seen.size()) == cursor.integer("unique"), "export_checkpoint_invalid");
        ensure(sha256_hex(chain + json::dump(json::Array{offset, line, count})) == cursor.str("checksum"),
               "export_checkpoint_invalid");
        input.remove_prefix(offset);
        s.visit.count("artifact_resumed_rows", static_cast<int>(count));
    }
    void remember(const std::string& key, const std::string& hash) {
        if (!kind.empty()) keys.push(json::Array{key, hash});
    }
    void commit(long long offset, long long line, long long count, size_t unique) {
        if (kind.empty()) return;
        auto& state = s.visit.state;
        auto encoded = json::dump(keys);
        state.control_set(kind, std::to_string(batches++), encoded);
        chain = sha256_hex(chain + encoded);
        auto checksum = sha256_hex(chain + json::dump(json::Array{offset, line, count}));
        keys = Value::array();
        state.control_set(kind, "cursor",
                          json::dump(fields({{"source", digest},
                                             {"checksum", checksum},
                                             {"batches", batches},
                                             {"line", line},
                                             {"offset", offset},
                                             {"count", count},
                                             {"unique", unique}})));
    }
    void complete() {
        if (!kind.empty() && batches) s.visit.state.control_clear(kind);
    }
};
struct Window {
    File file;
    std::string inflated;
    std::shared_ptr<const PinnedInput> prior;

    Window(Session& s, const std::string& name, const std::string& expected) {
        auto* cache = s.visit.artifact_inputs();
        std::string key;
        auto revalidate = s.settings.find("revalidate_pinned");
        if (cache && revalidate && revalidate->as_bool() && !expected.empty()) {
            const auto& site = s.visit.site;
            const auto& spec = s.visit.spec;
            const auto gate = s.visit.gate(s.seed.url);
            if (gate.ok && gate.decision) {
                const auto& d = *gate.decision;
                key = sha256_hex(json::dump(json::Array{s.seed.url, name, expected, spec.record_source, site.via_tor,
                                                        site.user_agent, spec.impersonation_profile,
                                                        spec.accept_language, d.id, d.decided_at, d.ua, d.robots}));
                prior = cache->find(key);
            }
        }
        file = s.fetch(name, {}, prior.get());
        if (file.validated_from.empty() && prior) {
            cache->discard(key);
            prior.reset();
        }
        ensure(expected.empty() || file.raw.sha256 == expected, "export_checksum_mismatch");
        std::string_view input = file.raw.body;
        if (input.starts_with("\x1f\x8b")) {
            if (prior) {
                s.expanded -= static_cast<long long>(prior->expanded.size());
                ensure(s.expanded >= 0, "artifact_expansion_limit");
                s.visit.count("artifact_reused_expansion", static_cast<int>(prior->expanded.size()));
            } else {
                size_t used = 0;
                while (!input.empty()) {
                    s.progress();
                    inflated += inflate_member(input, s.expanded, used);
                    input.remove_prefix(used);
                }
                s.visit.count("artifact_expanded_bytes", static_cast<int>(inflated.size()));
            }
        }
        if (!prior && !key.empty() && file.raw.body.size() + inflated.size() <= InputCache::limit &&
            reusable_validator(file.got.response)) {
            auto saved = std::make_shared<PinnedInput>();
            saved->original = file.raw;
            saved->etag = file.got.response.header("etag");
            saved->acquired_at = utc_iso(s.visit.now());
            saved->expanded = std::move(inflated);
            if (s.settings.has("first_line") && saved->charge() <= InputCache::limit) {
                saved->index_lines();
                s.visit.count("artifact_indexed_bytes", static_cast<int>(saved->original.body.starts_with("\x1f\x8b")
                                                                             ? saved->expanded.size()
                                                                             : saved->original.body.size()));
            }
            cache->store(key, saved);
            prior = std::move(saved);
        }
    }

    std::string_view bytes() const {
        std::string_view result = file.raw.body;
        if (result.starts_with("\x1f\x8b")) result = prior ? prior->expanded : inflated;
        if (result.starts_with("\xef\xbb\xbf")) result.remove_prefix(3);
        return result;
    }

    void seek(std::string_view& remaining, long long& line, long long first) const {
        if (line || !prior) return;
        const auto blocks = std::min(static_cast<size_t>(first - 1) / PinnedInput::stride, prior->offsets.size());
        if (!blocks) return;
        remaining.remove_prefix(prior->offsets[blocks - 1]);
        line = static_cast<long long>(blocks * PinnedInput::stride);
    }
};

struct Release {
    Session& s;
    std::string version, manifest;
    std::map<std::string, std::string> seen;
    long long total = 0;
    void rows(const std::string& part, const std::string& format, const std::string& expected) {
        Window window(s, part, expected);
        const auto& file = window.file;
        const auto name = part.empty() ? "file" : part;
        auto input = window.bytes();
        long long line = 0;
        const auto length = input.size();
        ImportCursor cursor(s, file);
        cursor.resume(input, line, total, seen);
        std::vector<Row> rows;
        size_t buffered = 0;
        auto flush = [&] {
            s.emit_rows(file, std::exchange(rows, {}),
                        [&] { cursor.commit(length - input.size(), line, total, seen.size()); });
            buffered = 0;
        };
        auto read = [&](Value row) {
            s.progress();
            ensure(++total <= s.settings.integer("max_objects"), "artifact_object_limit");
            auto* id = row.find(s.settings.str("key"));
            ensure(id && (id->is_int() || id->is_string()), "export_missing_key");
            auto key = id->is_int() ? std::to_string(id->as_int()) : id->as_string();
            ensure(!key.empty() && key.size() <= 512, "export_missing_key");
            auto text = json::dump(row);
            ensure(text.size() <= 262144 && utf8_sanitize(text) == text, "export_row_limit");
            auto hash = ai::content_digest_of(row);
            auto [last, fresh] = seen.emplace(key, hash);
            if (!fresh) {
                ensure(last->second == hash, "export_conflicting_key");
                s.visit.count("export_repeated");
                return;
            }
            cursor.remember(key, hash);
            auto info =
                fields({{"row", line}, {"key", key}, {"release", version}, {"part", name}, {"encoding", format}});
            if (!manifest.empty()) info.set("manifest_sha256", manifest);
            buffered += text.size();
            rows.push_back({name + "#" + std::to_string(line), std::move(text), json::dump(json::Array{version, key}),
                            std::move(info)});
            if (rows.size() == 64 || buffered >= 524288) flush();
        };
        try {
            if (format == "csv") {
                each_csv_row(
                    input,
                    [&](Value row) {
                        ++line;
                        read(std::move(row));
                    },
                    true);
            } else {
                const auto first = s.settings.integer("first_line", 1);
                const auto last = s.settings.integer("last_line", std::numeric_limits<long long>::max());
                window.seek(input, line, first);
                const auto start = input.size();
                while (!input.empty() && line < last) {
                    auto n = input.find('\n');
                    auto record = input.substr(0, n);
                    input.remove_prefix(n == input.npos ? input.size() : n + 1);
                    ++line;
                    if (line < first) {
                        if (line % 4096 == 0) s.progress();
                        continue;
                    }
                    ensure(record.size() <= 262144, "export_row_limit");
                    if (record.find_first_not_of("\r \t") == record.npos) continue;
                    auto row = parse_json(record);
                    ensure(row.is_object(), "export_row_invalid");
                    read(std::move(row));
                }
                s.visit.count("artifact_scanned_bytes", static_cast<int>(start - input.size()));
                if (s.settings.has("last_line")) ensure(line == last, "export_window_incomplete");
            }
        } catch (const Failure&) {
            // The failing row may already have advanced the parser. Leave
            // the durable cursor at the preceding fully committed batch.
            s.emit_rows(file, std::move(rows));
            throw;
        }
        flush();
        cursor.complete();
    }
};
}  // namespace
void bulk(Session& session) {
    const auto format = session.settings.str("format");
    Release release{session, {}, {}, {}};
    if (format != "export") return release.rows({}, format, session.settings.str("source_sha256"));
    auto file = session.fetch();
    ensure(file.raw.body.size() <= 1048576, "export_manifest_limit");
    auto root = parse_json(file.raw.body);
    release.version = root.str("release");
    release.manifest = file.raw.sha256;
    auto parts = root.find("parts");
    ensure(!release.version.empty() && release.version.size() <= 256 && parts && parts->is_array() && parts->size() &&
               parts->size() <= 4096,
           "export_invalid_manifest");
    std::set<std::string> names;
    for (const auto& part : parts->as_array()) {
        const auto name = part.str("path"), encoding = part.str("format");
        ensure(safe_name(name) && names.insert(name).second && (encoding == "csv" || encoding == "jsonl") &&
                   part.str("sha256").size() == 64,
               "export_invalid_part");
    }
    auto& state = session.visit.state;
    const auto key = sha256_hex(session.visit.spec.watch_id + "\n" + session.seed.url + "\n" + release.version);
    if (auto pinned = state.control_get("artifact-release", key))
        ensure(*pinned == release.manifest, "export_release_changed");
    else
        state.control_set("artifact-release", key, release.manifest);
    session.emit(file, "manifest", release.version,
                 fields({{"release", release.version}, {"parts", static_cast<long long>(parts->size())}}),
                 "manifest:" + release.version);
    for (const auto& part : parts->as_array()) {
        release.rows(part.str("path"), part.str("format"), part.str("sha256"));
    }
}
}  // namespace ghn::artifacts
