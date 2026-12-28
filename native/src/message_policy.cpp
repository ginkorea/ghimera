#include "spec.hpp"

#include <algorithm>

#include "compat/messages.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

static bool valid_public_path(const std::string& path) {
    static const Regex segments(R"(\A/(?:[A-Za-z0-9._~-]+/)*[A-Za-z0-9._~-]+/?\z)");
    return segments.search(path) && !ends_with(path, "/.") && !ends_with(path, "/..") &&
           path.find("/./") == std::string::npos && path.find("/../") == std::string::npos;
}

bool directory_host(const std::string& host) {
    return host == compat::messages::archive_host || host == compat::messages::www_host;
}

PublicPageAccess Site::public_page_access(const std::string& url) const {
    const auto parts = url_split(url);
    const auto host = public_http_host(url);
    if (parts.scheme != "https" || host.empty() || !allows(host) || !valid_public_path(parts.path))
        return PublicPageAccess::out_of_scope;
    const bool server_pages = directory_host(host);
    if (server_pages) {
        if (!starts_with(parts.path, "/servers/")) return PublicPageAccess::out_of_scope;
    } else if (public_pages != PublicPages::archive && !ends_with(host, ".test")) {
        return PublicPageAccess::out_of_scope;
    }
    const bool in_scope = std::any_of(public_paths.begin(), public_paths.end(), [&](const std::string& path) {
        if (server_pages && !starts_with(path, "/servers/")) return false;
        return parts.path == path || starts_with(parts.path, path + "/");
    });
    if (!in_scope) return PublicPageAccess::out_of_scope;
    const auto fetch_url = url_defrag(url);
    if (std::any_of(stop.begin(), stop.end(),
                    [&](const auto& pattern) { return Regex(pattern).search(fetch_url).has_value(); }))
        return PublicPageAccess::excluded;
    return PublicPageAccess::allowed;
}

void validate_public_pages(const Site& site, const RecordContract& output) {
    using strict::refuse;
    const bool directory = site.public_pages == PublicPages::directory;
    if (output.public_paths() != directory)
        refuse("spec.sites", "the reviewed public directory requires its own output and path mapping");
    if (!site.public_archive()) return;
    if (!directory && (output.pages != PageContract::discussion || !site.message_rows))
        refuse("spec.sites", "configure message_rows and public_paths with a discussion output");
    if (site.terms_decision.empty() || site.public_paths.empty())
        refuse("spec.sites", "public message pages require approved paths and a pinned terms decision");
    for (const auto& path : site.public_paths)
        if (!valid_public_path(path) || ends_with(path, "/"))
            refuse("spec.sites.public_paths", "name absolute path prefixes without a trailing slash");
    for (const auto& host : site.hosts)
        if (host.empty() || starts_with(host, ".") || (!directory && directory_host(host)))
            refuse("spec.sites.hosts", "use exact hosts and keep reviewed directory hosts on their approved output");
    if (!site.cookies.empty() || !site.session_headers.empty() || site.robots.mode != "honor" || site.render_html ||
        site.attended_browser || site.grounding || site.media.capture || site.conversation ||
        !site.document_config_sha256.empty() || !site.extraction.author.empty() ||
        !site.extraction.author_pattern.empty())
        refuse("spec.sites", "public message pages require unauthenticated HTML with robots and page scope");
    if (!directory && (!site.read_linked.empty() || site.references || site.publisher_comments || site.dynamic))
        refuse("spec.sites", "message rows may only traverse their approved public pages");
    if (site.message_rows && (site.item_kind != "channel_message" || !site.item_id_pattern.empty()))
        refuse("spec.sites.message_rows", "requires channel_message item kind and row-based identity");
    for (const auto& seed : site.seeds) {
        if (!site.allows_public_url(seed.url))
            refuse("spec.sites.seeds", "choose a seed within the approved public paths");
        if (site.message_rows) {
            if (seed.kind != "item" && seed.kind != "list")
                refuse("spec.sites.seeds", "HTML messages require item or list seeds");
            if (!site.message_rows->next.empty() && seed.kind != "item")
                refuse("spec.sites.seeds", "message pagination starts from pinned item pages");
        } else if (seed.kind != "item" && seed.kind != "list" &&
                   !(seed.kind == "api" && seed.api->credential_env.empty() && seed.records->author_id.empty() &&
                     seed.records->author_name.empty()))
            refuse("spec.sites.seeds", "choose public HTML or unauthenticated structured replay");
    }
}
}  // namespace ghn
