#pragma once

#include <optional>
#include <string>
#include <vector>

namespace ghn {
namespace strict {
class Model;
}
struct Site;
struct Seed;

enum class PostRoute { none, section, feed, search };

struct OwnerPostCommentRecipe {
    std::string list_url, replies_url, permalink;
    std::string rows, id, body, parent, author_id, author_name, published, next, total_pages, inline_replies,
        reply_count;
    std::string body_format = "text", timezone = "Asia/Seoul", first = "1";
    std::vector<int> revisit_after_seconds;
    int pages_per_run = 20, items_per_run = 100, visits_per_run = 20;
    int backfill_seconds = 86400;
    long long max_page_bytes = 2 * 1024 * 1024;
};

struct OwnerPostRecipe {
    std::string kind, lead_pattern, next_pattern, public_url, article_url, author_scope;
    std::string community_url, cafe_home_url, reactions_url;
    std::string rss_url, space, language = "ko";
    std::string diagnostic(const char* name) const;
    bool pages() const { return kind == "page"; }
    const std::string& scope() const { return space.empty() ? kind : space; }
    std::vector<std::string> rss_owners;
    int search_pages = 5, max_attempts = 5, seen_retention_days = 30;
    int rss_refresh_seconds = 3600, rss_per_run = 600, max_watch_blogs = 5000;
    std::optional<OwnerPostCommentRecipe> comments;
};

void read_owner_seed(strict::Model&, Seed&);
void read_owner_post(strict::Model&, Site&, bool version_two);
void check_owner_seed(const Site&, const Seed&, const std::string& location);
}  // namespace ghn
