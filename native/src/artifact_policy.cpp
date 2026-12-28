#include "artifact_policy.hpp"
#include "url.hpp"
#include "strict.hpp"
#include <algorithm>
namespace ghn::artifacts {
using strict::refuse;
bool needs_originals(const Spec& spec) {
    for (auto& site : spec.sites)
        for (auto& seed : site.seeds)
            if (seed.kind == "artifact") return true;
    return false;
}
bool safe_name(const std::string& name) {
    return !name.empty() && name.size() <= 255 && name.front() != '.' &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
               std::string::npos;
}
json::Value validate(const json::Value& raw, const std::string& url, const std::string& where) {
    strict::Model m(raw, where);
    const auto u = url_split(url);
    if (!is_authored_http_url(url) || u.has_query || u.has_fragment || !safe_name(u.path.substr(u.path.rfind('/') + 1)))
        refuse(where, "use a fixed public file URL without query, fragment or credentials");
    const auto kind = m.literal("format", "",
                                {"warc", "cdx", "cdxj", "csv", "jsonl", "export", "xlsx", "pptx", "html_table", "audio",
                                 "video", "hls", "media", "vtt", "srt", "transcript"});
    if (!m.boolean("retain_original", false)) refuse(where, "approve full original storage with retain_original");
    if (!m.boolean("deliver_original", false))
        refuse(where, "approve full collection delivery with deliver_original, including hidden source bytes");
    m.boolean("research_original", false);
    m.integer("max_expanded_bytes", 16777216, 1024, 134217728);
    const auto budget = m.integer("max_bytes", 16777216, 1024, 536870912);
    m.integer("max_objects", 4096, 1, 100000);
    const auto names = m.strs("members");
    if (names.size() > 4096) refuse(where, "too many approved members");
    for (auto& name : names)
        if (!safe_name(name)) refuse(where, "use exact sibling file names");
    if (kind == "warc" || kind == "cdx" || kind == "cdxj") {
        auto target = m.str("target", "", true);
        if (!is_authored_http_url(target) || url_split(target).has_query || url_split(target).has_fragment)
            refuse(where, "give an exact credential-free archive target");
        if (kind != "warc" && names.empty()) refuse(where, "approve archive files in members");
    }
    if (kind == "csv" || kind == "jsonl" || kind == "export") {
        if (m.str("key", "id").empty()) refuse(where, "name a stable row key");
        if (kind == "export" && names.empty()) refuse(where, "approve manifest parts in members");
    }
    if (kind == "jsonl" && (raw.has("first_line") || raw.has("last_line") || raw.has("source_sha256"))) {
        if (!raw.has("first_line") || !raw.has("last_line"))
            refuse(where, "set first_line and last_line together for a pinned JSONL window");
        auto first = m.integer("first_line", 0, 1, 100000000);
        m.integer("last_line", 0, first, 100000000);
        const auto hash = m.str("source_sha256", "", true);
        if (hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != std::string::npos)
            refuse(where, "pin the complete original file with source_sha256");
    }
    if (raw.has("revalidate_pinned") && m.boolean("revalidate_pinned", false) &&
        (raw.has("local_sha256") || !(kind == "export" || (kind == "jsonl" && raw.has("source_sha256")))))
        refuse(where, "revalidate_pinned requires remote checksummed export parts or a pinned JSONL window");
    if (kind == "media" || kind == "hls" || kind == "audio" || kind == "video" || kind == "vtt" || kind == "srt" ||
        kind == "transcript") {
        if ((kind == "media" || kind == "hls") && names.empty())
            refuse(where, "list approved media, segment and track names in members");
        m.integer("max_segments", 1024, 1, 10000);
        if (kind == "media") m.integer("max_renditions", 8, 1, 256);
        if (kind == "srt" || kind == "vtt" || kind == "transcript") m.str("language", "und");
    }
    if ((kind == "audio" || kind == "video") && m.get("sha256")) {
        const auto digest = m.str("sha256", "");
        if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos ||
            raw.has("local_sha256"))
            refuse(where, "remote ranges require an exact lowercase SHA-256 and no local input");
        m.integer("size", 0, 1, budget);
        m.integer("chunk_bytes", 1048576, 256, 8388608);
    }
    if (kind == "xlsx") {
        m.strs("sheets");
        m.boolean("include_hidden", false);
    }
    if (kind == "pptx") {
        m.boolean("include_hidden", false);
        m.boolean("include_notes", false);
    }
    if (auto files = m.get("local_sha256")) {
        if (!files->is_object() || files->size() > 4097 || !files->has(u.path.substr(u.path.rfind('/') + 1)))
            refuse(where, "pin each local file by name and SHA-256");
        for (auto& [name, digest] : files->members())
            if (!safe_name(name) || !digest.is_string() || digest.as_string().size() != 64 ||
                digest.as_string().find_first_not_of("0123456789abcdef") != std::string::npos)
                refuse(where, "use safe file names and lowercase SHA-256 digests");
        m.put("local_sha256", *files);
    }
    m.finish();
    return m.out();
}
void check_transfer(const json::Value& a, long long requests, long long bytes, const std::string& where) {
    if (!a.has("sha256")) return;
    const auto chunk = a.integer("chunk_bytes"), size = a.integer("size");
    if (!chunk || !requests || (size + chunk - 1) / chunk > requests || std::min(chunk, size) > bytes / requests ||
        size + 256 > bytes)
        refuse(where, "allow enough requests for all ranges, a per-request byte share for one chunk and 256 bytes for "
                      "the reference");
}
void check_site(const Spec& spec, const Site& site, const Seed& seed) {
    if (seed.artifact.has("first_line") &&
        seed.artifact.integer("last_line") - seed.artifact.integer("first_line") + 1 >
            std::min<long long>(site.max_items_per_run, seed.artifact.integer("max_objects")))
        refuse("site.artifact", "select a line window within both max_objects and max_items_per_run");
    if (seed.artifact.has("size") &&
        std::min(seed.artifact.integer("chunk_bytes"), seed.artifact.integer("size")) > spec.max_body_bytes)
        refuse("site.artifact", "chunk exceeds the response limit");
    if (site.keeps_discovery_url() || spec.output().public_paths() || site.seeds.size() != 1 ||
        !site.allows(url_host(seed.url)) || site.render_html || site.grounding || site.thread ||
        site.attended_browser || site.references || !site.read_linked.empty() || !site.follow.empty() ||
        !site.paginate.empty() || !site.stop.empty() || !site.cookies.empty() || !site.session_headers.empty())
        refuse("site.artifact", "use one fixed file per site without browsing, session, follow or discovery settings");
}
}  // namespace ghn::artifacts
