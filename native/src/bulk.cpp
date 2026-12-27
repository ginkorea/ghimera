#include "artifact_reader.hpp"
#include "csv_rows.hpp"
#include "record_json.hpp"
#include "util.hpp"
#include "state.hpp"
#include <map>
#include <utility>

namespace ghn::artifacts {
namespace {
using ai::fields;
struct Release {
    Session& s;
    std::string version, manifest;
    std::map<std::string, std::string> seen;
    long long total = 0;
    void rows(const File& file, const std::string& name, const std::string& format) {
        std::string expanded;
        std::string_view input = file.raw.body;
        if (input.starts_with("\x1f\x8b")) {
            size_t used = 0;
            while (!input.empty()) {
                s.progress();
                expanded += inflate_member(input, s.expanded, used);
                input.remove_prefix(used);
            }
            input = expanded;
        }
        if (input.starts_with("\xef\xbb\xbf")) input.remove_prefix(3);
        std::vector<Row> rows;
        size_t buffered = 0;
        auto flush = [&] {
            s.emit_rows(file, std::exchange(rows, {}));
            buffered = 0;
        };
        long long line = 0;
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
                while (!input.empty()) {
                    auto n = input.find('\n');
                    auto record = input.substr(0, n);
                    input.remove_prefix(n == input.npos ? input.size() : n + 1);
                    ++line;
                    ensure(record.size() <= 262144, "export_row_limit");
                    if (record.find_first_not_of("\r \t") == record.npos) continue;
                    auto row = parse_json(record);
                    ensure(row.is_object(), "export_row_invalid");
                    read(std::move(row));
                }
            }
        } catch (const Failure&) {
            flush();
            throw;
        }
        flush();
    }
};
}  // namespace
void bulk(Session& session) {
    auto file = session.fetch();
    const auto format = session.settings.str("format");
    Release release{session, {}, {}, {}};
    if (format != "export") return release.rows(file, "file", format);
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
        auto member = session.fetch(part.str("path"));
        ensure(member.raw.sha256 == part.str("sha256"), "export_checksum_mismatch");
        release.rows(member, part.str("path"), part.str("format"));
    }
}
}  // namespace ghn::artifacts
