#pragma once

#include <span>
#include <string_view>

namespace ghn {
namespace delivery {
struct Rule;
}

// The output namespace is part of the authorization and storage key.
// It also limits what a reader may publish for existing consumers.
enum class AuthorScope { site, platform, reviewed_platform };
enum class Withdrawal { none, stream, mapped_api };
enum class StandingQueue { exclusive, per_watch, disjoint_seeds };
enum class PageContract { ordinary, discussion, article, published_article, public_messages, ranked_table, board };
enum class RecordExtension { none, channel_feed, channel_session, activity, owner_posts, change_stream };

struct RecordContract {
    std::string_view name;
    AuthorScope authors = AuthorScope::site;
    Withdrawal withdrawals = Withdrawal::none;
    PageContract pages = PageContract::ordinary;
    RecordExtension extension = RecordExtension::none;
    StandingQueue queue = StandingQueue::exclusive;
    bool refreshable = false;
    const delivery::Rule* delivery = nullptr;

    constexpr bool public_paths() const { return pages == PageContract::public_messages; }
    constexpr bool replay_only_api() const { return public_paths(); }
    constexpr bool links_from_text() const { return !attributed_links_only(); }
    constexpr bool attributed_links_only() const { return pages == PageContract::board; }
    constexpr bool supports_restricted_origin() const { return pages == PageContract::board; }
    constexpr bool published_articles() const { return pages == PageContract::published_article; }
    constexpr bool tracks_articles() const { return published_articles() || pages == PageContract::article; }
};

std::span<const RecordContract> record_contracts();
const RecordContract& record_contract(std::string_view name);

}  // namespace ghn
