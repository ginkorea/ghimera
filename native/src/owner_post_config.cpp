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

void read_owner_post(Model& m, Site& s, bool v2) {
    const auto& w = m.where();
    if (const auto* value = m.get(compat::posts::field)) {
        if (!v2) refuse(w, "owner-post requires watch/2");
        Model nav(*value, w + compat::posts::location);
        OwnerPostRecipe n;
        n.kind = nav.literal("kind", "", {"blog", "cafe", "news"});
        n.lead_pattern = nav.str("lead_pattern", "", true);
        n.next_pattern = nav.str("next_pattern", "");
        n.public_url = nav.str("public_url", "", true);
        n.article_url = nav.str("article_url", "", true);
        n.author_scope = nav.str("author_scope", "", true);
        n.community_url = nav.str("community_url", "");
        n.cafe_home_url = nav.str("cafe_home_url", "");
        n.reactions_url = nav.str("reactions_url", "");
        n.rss_url = nav.str("rss_url", "");
        n.rss_owners = nav.strs("rss_owners");
        n.search_pages = static_cast<int>(nav.integer("search_pages", 5, 1, 100));
        n.max_attempts = static_cast<int>(nav.integer("max_attempts", 5, 1, 100));
        n.seen_retention_days = static_cast<int>(nav.integer("seen_retention_days", 30, 1, 3650));
        n.rss_refresh_seconds = static_cast<int>(nav.integer("rss_refresh_seconds", 3600, 1, 86400 * 365));
        n.rss_per_run = static_cast<int>(nav.integer("rss_per_run", 600, 1, 5000));
        n.max_watch_blogs = static_cast<int>(nav.integer("max_watch_blogs", 5000, 1, 100000));
        if (const auto* configured = nav.get("comments")) {
            Model cm(*configured, nav.where() + ".comments");
            OwnerPostCommentRecipe comments;
            comments.list_url = cm.str("list_url", "", true);
            comments.replies_url = cm.str("replies_url", "");
            comments.permalink = cm.str("permalink", "");
            comments.rows = cm.str("rows", "", true);
            comments.id = cm.str("id", "", true);
            comments.body = cm.str("body", "", true);
            comments.parent = cm.str("parent", "");
            comments.author_id = cm.str("author_id", "");
            comments.author_name = cm.str("author_name", "");
            comments.published = cm.str("published", "");
            comments.next = cm.str("next", "");
            comments.total_pages = cm.str("total_pages", "");
            comments.inline_replies = cm.str("inline_replies", "");
            comments.reply_count = cm.str("reply_count", "");
            comments.body_format = cm.literal("body_format", "text", {"text", "html"});
            comments.timezone = cm.str("timezone", "Asia/Seoul");
            check_zone(comments.timezone, cm.where() + ".timezone");
            comments.first = cm.str("first", "1");
            comments.revisit_after_seconds = cm.ints("revisit_after_seconds", {3600, 86400});
            comments.pages_per_run = static_cast<int>(cm.integer("pages_per_run", 20, 1, 1000));
            comments.items_per_run = static_cast<int>(cm.integer("items_per_run", 100, 1, 10000));
            comments.visits_per_run = static_cast<int>(cm.integer("visits_per_run", 20, 1, 1000));
            comments.backfill_seconds = static_cast<int>(cm.integer("backfill_seconds", 86400, 0, 86400 * 30));
            comments.max_page_bytes = cm.integer("max_page_bytes", 2 * 1024 * 1024, 1024, 8 * 1024 * 1024);
            const auto scoped = [&](const std::string& endpoint) {
                auto parts = url_split(endpoint);
                return parts.scheme == "https" && s.allows(public_http_host(endpoint)) &&
                       parts.netloc.find('{') == std::string::npos;
            };
            if (!scoped(comments.list_url) || (!comments.replies_url.empty() && !scoped(comments.replies_url)) ||
                (!comments.permalink.empty() && !scoped(comments.permalink)))
                refuse(cm.where(), "comment endpoints require listed HTTPS origins with literal authorities");
            static const Regex placeholder(R"(\{(?:owner|post|club|parent|cursor|comment)\})");
            for (const auto* endpoint : {&comments.list_url, &comments.replies_url, &comments.permalink}) {
                if (placeholder.sub("", *endpoint).find_first_of("{}") != std::string::npos)
                    refuse(cm.where(), "unknown comment URL placeholder");
            }
            if (comments.list_url.find("{post}") == std::string::npos ||
                (!comments.replies_url.empty() &&
                 (comments.replies_url.find("{parent}") == std::string::npos || comments.reply_count.empty())))
                refuse(cm.where(),
                       "comment endpoints require post or reply-parent identity and a reply count for separate pages");
            if ((!comments.next.empty() && !comments.total_pages.empty()) ||
                ((!comments.next.empty() || !comments.total_pages.empty()) &&
                 (comments.list_url.find("{cursor}") == std::string::npos ||
                  (!comments.replies_url.empty() && comments.replies_url.find("{cursor}") == std::string::npos))))
                refuse(cm.where(), "choose one pagination field and provide cursor placeholders");
            static const Regex field(R"(\A[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*\z)");
            for (const auto* path : {&comments.rows, &comments.id, &comments.body, &comments.parent,
                                     &comments.author_id, &comments.author_name, &comments.published, &comments.next,
                                     &comments.total_pages, &comments.inline_replies, &comments.reply_count})
                if (!path->empty() && !field.search(*path))
                    refuse(cm.where(), "comment fields use dotted object paths");
            static const Regex first_page(R"(\A[0-9]{1,8}\z)");
            if (!comments.total_pages.empty() && !first_page.search(comments.first))
                refuse(cm.where(), "page-number pagination requires a numeric first page");
            if (comments.revisit_after_seconds.size() > 20 ||
                !std::is_sorted(comments.revisit_after_seconds.begin(), comments.revisit_after_seconds.end()) ||
                std::adjacent_find(comments.revisit_after_seconds.begin(), comments.revisit_after_seconds.end()) !=
                    comments.revisit_after_seconds.end() ||
                (!comments.revisit_after_seconds.empty() && comments.revisit_after_seconds.front() <= 0))
                refuse(cm.where(), "comment revisit offsets must be positive, increasing, and limited to twenty");
            cm.finish();
            nav.put("comments", cm.out());
            n.comments = std::move(comments);
        }
        check_patterns({n.lead_pattern, n.next_pattern}, nav.where());
        const Regex lead(n.lead_pattern);
        if (!lead.has_group("owner") || !lead.has_group("post"))
            refuse(nav.where(), "lead pattern requires owner and post groups");
        if (!n.next_pattern.empty() && !Regex(n.next_pattern).has_group("next"))
            refuse(nav.where(), "next pattern requires a next group");
        for (const auto* endpoint :
             {&n.public_url, &n.article_url, &n.community_url, &n.cafe_home_url, &n.reactions_url, &n.rss_url}) {
            if (endpoint->empty()) continue;
            const auto parsed = url_split(*endpoint);
            if (parsed.scheme != "https" || !s.allows(public_http_host(*endpoint)) ||
                parsed.netloc.find('{') != std::string::npos)
                refuse(nav.where(), "owner-post endpoints require a listed HTTPS origin and no authority template");
        }
        if (n.public_url.find("{owner}") == std::string::npos || n.public_url.find("{post}") == std::string::npos ||
            n.article_url.find("{post}") == std::string::npos ||
            (n.kind == "cafe" ? n.article_url.find("{club}") == std::string::npos || n.cafe_home_url.empty()
                              : n.article_url.find("{owner}") == std::string::npos))
            refuse(nav.where(), "owner-post article endpoints require their identity placeholders");
        if (!s.cookies.empty()) refuse(nav.where(), "owner-post public routes do not accept cookies");
        if ((!n.rss_url.empty() && (n.kind != "blog" || n.rss_url.find("{owner}") == std::string::npos)) ||
            (!n.rss_owners.empty() && n.rss_url.empty()))
            refuse(nav.where(), "the blog watchlist requires an RSS endpoint template");
        static const Regex blog_owner(R"(\A[a-zA-Z0-9_-]{3,40}\z)");
        for (const auto& owner : n.rss_owners)
            if (!blog_owner.search(owner)) refuse(nav.where(), "invalid blog watch ID");
        nav.finish();
        m.put(compat::posts::field, nav.out());
        s.owner_post = std::move(n);
    }
}

void check_owner_seed(const Site& s, const Seed& seed, const std::string& w) {
    const bool owner_post_seed = starts_with(seed.kind, compat::posts::prefix);
    if (owner_post_seed != s.owner_post.has_value()) refuse(w, "pair owner-post sites with owner-post seeds");
    if (owner_post_seed && (url_split(seed.url).scheme != "https" || !s.allows(public_http_host(seed.url)) ||
                            (seed.kind == compat::posts::rss && s.owner_post->kind != "blog") ||
                            (seed.kind == compat::posts::section && s.owner_post->kind != "news")))
        refuse(w, "owner-post discovery requires a listed HTTPS origin and a compatible route");
}
}  // namespace ghn
