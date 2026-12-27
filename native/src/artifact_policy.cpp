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
    if (!m.boolean("retain_original", false))
        refuse(where, "approve full original storage and collection delivery with retain_original");
    m.boolean("research_original", false);
    m.integer("max_expanded_bytes", 16777216, 1024, 134217728);
    m.integer("max_bytes", 16777216, 1024, 536870912);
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
    if (kind == "media" || kind == "hls" || kind == "audio" || kind == "video" || kind == "vtt" || kind == "srt" ||
        kind == "transcript") {
        if ((kind == "media" || kind == "hls") && names.empty())
            refuse(where, "list approved media, segment and track names in members");
        m.integer("max_segments", 1024, 1, 10000);
        if (kind == "media") m.integer("max_renditions", 8, 1, 256);
        if (kind == "srt" || kind == "vtt" || kind == "transcript") m.str("language", "und");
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
void check_site(const Spec& spec, const Site& site, const Seed& seed) {
    if (spec.publisher_articles || spec.rules().public_paths_only || site.seeds.size() != 1 ||
        !site.allows(url_host(seed.url)) || site.render_html || site.grounding || site.thread ||
        site.attended_browser || site.references || !site.read_linked.empty() || !site.follow.empty() ||
        !site.paginate.empty() || !site.stop.empty() || !site.cookies.empty() || !site.session_headers.empty())
        refuse("site.artifact", "use one fixed file per site without browsing, session, follow or discovery settings");
}
}  // namespace ghn::artifacts
