#include "record_contract.hpp"

#include <algorithm>

#include "compat/records.hpp"

namespace ghn {
namespace {
using namespace compat::records;

// Preserve the historic order in the public capabilities response. Unknown
// names get the ordinary constraints and still need separate delivery approval.
constexpr RecordContract contracts[] = {
    {.name = news, .pages = PageContract::published_article, .refreshable = true},
    {.name = official, .pages = PageContract::published_article},
    {.name = stream,
     .authors = AuthorScope::reviewed_platform,
     .withdrawals = Withdrawal::stream,
     .extension = RecordExtension::change_stream},
    {.name = community, .authors = AuthorScope::reviewed_platform},
    {.name = video, .authors = AuthorScope::reviewed_platform, .extension = RecordExtension::channel_feed},
    {.name = channel, .authors = AuthorScope::platform, .extension = RecordExtension::channel_session},
    {.name = forum},
    {.name = activity, .extension = RecordExtension::activity},
    {.name = posts, .extension = RecordExtension::owner_posts},
    {.name = messages, .withdrawals = Withdrawal::mapped_api, .pages = PageContract::public_messages},
    {.name = board, .pages = PageContract::board, .queue = StandingQueue::disjoint_seeds},
    {.name = outlet, .pages = PageContract::article, .queue = StandingQueue::per_watch},
    {.name = calendar},
    {.name = ranking, .pages = PageContract::ranked_table},
};
constexpr RecordContract ordinary{};
}  // namespace

std::span<const RecordContract> record_contracts() {
    return contracts;
}

const RecordContract& record_contract(std::string_view name) {
    const auto it = std::ranges::find(contracts, name, &RecordContract::name);
    return it == std::end(contracts) ? ordinary : *it;
}
}  // namespace ghn
