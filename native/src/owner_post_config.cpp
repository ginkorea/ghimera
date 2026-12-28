#include "compat/posts.hpp"
#include "owner_post_config.hpp"

#include <algorithm>
#include "rx.hpp"
#include "spec.hpp"
#include "spec_checks.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
using strict::Model;
using strict::refuse;

std::string OwnerPostRecipe::diagnostic(const char* name) const {
    return std::string(pages() ? "owner_post_" : compat::posts::prefix) + name;
}

void read_owner_seed(Model& seed, Seed& out) {
    if (out.kind == "owner_post") {
        const auto route = seed.literal("discovery", "section", {"feed", "section", "search"});
        out.owner_route = route == "section" ? PostRoute::section
                          : route == "feed"  ? PostRoute::feed
                                             : PostRoute::search;
        if (out.owner_route == PostRoute::search) out.owner_post_query = seed.str("query", "", true);
    } else if (out.kind == compat::posts::search) {
        out.owner_route = PostRoute::search;
        out.owner_post_query = seed.str(compat::posts::query, "", true);
    } else if (out.kind == compat::posts::rss)
        out.owner_route = PostRoute::feed;
    else if (out.kind == compat::posts::section)
        out.owner_route = PostRoute::section;
}

namespace {
std::optional<OwnerPostCommentRecipe> read_comments(Model& settings, const Site& site, bool pages) {
    if (const auto* configured = settings.get("comments")) {
        Model mapping(*configured, settings.where() + ".comments");
        OwnerPostCommentRecipe comments;
        comments.list_url = mapping.str("list_url", "", true);
        comments.replies_url = mapping.str("replies_url", "");
        comments.permalink = mapping.str("permalink", "");
        comments.rows = mapping.str("rows", "", true);
        comments.id = mapping.str("id", "", true);
        comments.body = mapping.str("body", "", true);
        comments.parent = mapping.str("parent", "");
        comments.author_id = mapping.str("author_id", "");
        comments.author_name = mapping.str("author_name", "");
        comments.published = mapping.str("published", "");
        comments.next = mapping.str("next", "");
        comments.total_pages = mapping.str("total_pages", "");
        comments.inline_replies = mapping.str("inline_replies", "");
        comments.reply_count = mapping.str("reply_count", "");
        comments.body_format = mapping.literal("body_format", "text", {"text", "html"});
        comments.timezone = mapping.str("timezone", pages ? site.extraction.timezone : "Asia/Seoul");
        check_zone(comments.timezone, mapping.where() + ".timezone");
        comments.first = mapping.str("first", "1");
        comments.revisit_after_seconds = mapping.ints("revisit_after_seconds", {3600, 86400});
        comments.pages_per_run = static_cast<int>(mapping.integer("pages_per_run", 20, 1, 1000));
        comments.items_per_run = static_cast<int>(mapping.integer("items_per_run", 100, 1, 10000));
        comments.visits_per_run = static_cast<int>(mapping.integer("visits_per_run", 20, 1, 1000));
        comments.backfill_seconds = static_cast<int>(mapping.integer("backfill_seconds", 86400, 0, 86400 * 30));
        comments.max_page_bytes = mapping.integer("max_page_bytes", 2 * 1024 * 1024, 1024, 8 * 1024 * 1024);
        const auto scoped = [&](const std::string& endpoint) {
            auto parts = url_split(endpoint);
            return parts.scheme == "https" && site.allows(public_http_host(endpoint)) &&
                   parts.netloc.find('{') == std::string::npos;
        };
        if (!scoped(comments.list_url) || (!comments.replies_url.empty() && !scoped(comments.replies_url)) ||
            (!comments.permalink.empty() && !scoped(comments.permalink)))
            refuse(mapping.where(), "comment endpoints require listed HTTPS origins with literal authorities");
        static const Regex placeholder(R"(\{(?:owner|post|club|parent|cursor|comment)\})");
        for (const auto* endpoint : {&comments.list_url, &comments.replies_url, &comments.permalink}) {
            if (placeholder.sub("", *endpoint).find_first_of("{}") != std::string::npos)
                refuse(mapping.where(), "unknown comment URL placeholder");
        }
        if (comments.list_url.find("{post}") == std::string::npos ||
            (!comments.replies_url.empty() &&
             (comments.replies_url.find("{parent}") == std::string::npos || comments.reply_count.empty())))
            refuse(mapping.where(),
                   "comment endpoints require post or reply-parent identity and a reply count for separate pages");
        if ((!comments.next.empty() && !comments.total_pages.empty()) ||
            ((!comments.next.empty() || !comments.total_pages.empty()) &&
             (comments.list_url.find("{cursor}") == std::string::npos ||
              (!comments.replies_url.empty() && comments.replies_url.find("{cursor}") == std::string::npos))))
            refuse(mapping.where(), "choose one pagination field and provide cursor placeholders");
        static const Regex field(R"(\A[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*\z)");
        for (const auto* path : {&comments.rows, &comments.id, &comments.body, &comments.parent, &comments.author_id,
                                 &comments.author_name, &comments.published, &comments.next, &comments.total_pages,
                                 &comments.inline_replies, &comments.reply_count})
            if (!path->empty() && !field.search(*path))
                refuse(mapping.where(), "comment fields use dotted object paths");
        static const Regex first_page(R"(\A[0-9]{1,8}\z)");
        if (!comments.total_pages.empty() && !first_page.search(comments.first))
            refuse(mapping.where(), "page-number pagination requires a numeric first page");
        if (comments.revisit_after_seconds.size() > 20 ||
            !std::is_sorted(comments.revisit_after_seconds.begin(), comments.revisit_after_seconds.end()) ||
            std::adjacent_find(comments.revisit_after_seconds.begin(), comments.revisit_after_seconds.end()) !=
                comments.revisit_after_seconds.end() ||
            (!comments.revisit_after_seconds.empty() && comments.revisit_after_seconds.front() <= 0))
            refuse(mapping.where(), "comment revisit offsets must be positive, increasing, and limited to twenty");
        mapping.finish();
        settings.put("comments", mapping.out());
        return comments;
    }
    return {};
}

void check_endpoints(const OwnerPostRecipe& recipe, const Site& site, const std::string& where) {
    check_patterns({recipe.lead_pattern, recipe.next_pattern}, where);
    const Regex lead(recipe.lead_pattern);
    if (!lead.has_group("owner") || !lead.has_group("post"))
        refuse(where, "lead pattern requires owner and post groups");
    if (!recipe.next_pattern.empty() && !Regex(recipe.next_pattern).has_group("next"))
        refuse(where, "next pattern requires a next group");
    for (const auto* endpoint : {&recipe.public_url, &recipe.article_url, &recipe.community_url, &recipe.cafe_home_url,
                                 &recipe.reactions_url, &recipe.rss_url}) {
        if (endpoint->empty()) continue;
        const auto parsed = url_split(*endpoint);
        if (parsed.scheme != "https" || !site.allows(public_http_host(*endpoint)) ||
            parsed.netloc.find('{') != std::string::npos)
            refuse(where, "owner-post endpoints require a listed HTTPS origin and no authority template");
    }
    if (recipe.public_url.find("{owner}") == std::string::npos ||
        recipe.public_url.find("{post}") == std::string::npos ||
        recipe.article_url.find("{post}") == std::string::npos ||
        (recipe.kind == "cafe" ? recipe.article_url.find("{club}") == std::string::npos || recipe.cafe_home_url.empty()
                               : recipe.article_url.find("{owner}") == std::string::npos))
        refuse(where, "owner-post article endpoints require their identity placeholders");
    if (!site.cookies.empty()) refuse(where, "owner-post public routes do not accept cookies");
    if ((!recipe.rss_url.empty() &&
         ((!recipe.pages() && recipe.kind != "blog") || recipe.rss_url.find("{owner}") == std::string::npos)) ||
        (!recipe.rss_owners.empty() && recipe.rss_url.empty()))
        refuse(where, "the owner watchlist requires an RSS endpoint template");
    if (recipe.pages()) {
        static const Regex placeholder(R"(\{(?:owner|post)\})");
        for (const auto* url : {&recipe.public_url, &recipe.article_url, &recipe.community_url, &recipe.rss_url})
            if (placeholder.sub("", *url).find_first_of("{}") != std::string::npos)
                refuse(where, "unknown owner-post URL placeholder");
        if (recipe.rss_url.find("{post}") != std::string::npos)
            refuse(where, "a feed URL can only depend on its owner");
    }
    static const Regex feed_owner(R"(\A[a-zA-Z0-9_-]{3,40}\z)");
    for (const auto& owner : recipe.rss_owners)
        if (!feed_owner.search(owner)) refuse(where, "invalid feed owner ID");
}
}  // namespace

void read_owner_post(Model& model, Site& site, bool v2) {
    const auto& location = model.where();
    const bool pages = model.get("owner_post");
    const std::string field = pages ? "owner_post" : compat::posts::field;
    const auto* value = model.get(field);
    if (!value) return;
    if (!v2) refuse(location, "owner-post requires watch/2");
    Model settings(*value, location + "." + field);
    OwnerPostRecipe recipe;
    if (pages) {
        recipe.kind = "page";
        recipe.space = "page." + site.site_id;
        recipe.language = site.extraction.language;
    } else
        recipe.kind = settings.literal("kind", "", {"blog", "cafe", "news"});
    recipe.lead_pattern = settings.str("lead_pattern", "", true);
    recipe.next_pattern = settings.str("next_pattern", "");
    recipe.public_url = settings.str("public_url", "", true);
    recipe.article_url = settings.str("article_url", "", true);
    recipe.author_scope = settings.str("author_scope", "", true);
    recipe.community_url = settings.str("community_url", "");
    if (!pages) {
        recipe.cafe_home_url = settings.str("cafe_home_url", "");
        recipe.reactions_url = settings.str("reactions_url", "");
    }
    recipe.rss_url = settings.str("rss_url", "");
    recipe.rss_owners = settings.strs("rss_owners");
    recipe.search_pages = static_cast<int>(settings.integer("search_pages", 5, 1, 100));
    recipe.max_attempts = static_cast<int>(settings.integer("max_attempts", 5, 1, 100));
    recipe.seen_retention_days = static_cast<int>(settings.integer("seen_retention_days", 30, 1, 3650));
    recipe.rss_refresh_seconds = static_cast<int>(settings.integer("rss_refresh_seconds", 3600, 1, 86400 * 365));
    recipe.rss_per_run = static_cast<int>(settings.integer("rss_per_run", 600, 1, 5000));
    recipe.max_watch_blogs =
        static_cast<int>(settings.integer(pages ? "max_owners" : "max_watch_blogs", 5000, 1, 100000));
    recipe.comments = read_comments(settings, site, pages);
    check_endpoints(recipe, site, settings.where());
    settings.finish();
    model.put(field, settings.out());
    site.owner_post = std::move(recipe);
}

void check_owner_seed(const Site& s, const Seed& seed, const std::string& w) {
    const bool owner_post_seed = seed.owner_route != PostRoute::none;
    if (owner_post_seed != s.owner_post.has_value()) refuse(w, "pair owner-post sites with owner-post seeds");
    if (owner_post_seed &&
        (s.owner_post->pages() != (seed.kind == "owner_post") || url_split(seed.url).scheme != "https" ||
         !s.allows(public_http_host(seed.url)) || (seed.kind == compat::posts::rss && s.owner_post->kind != "blog") ||
         (seed.kind == compat::posts::section && s.owner_post->kind != "news")))
        refuse(w, "owner-post discovery requires a listed HTTPS origin and a compatible route");
}
}  // namespace ghn
