#include "record_contract.hpp"

#include <algorithm>

#include "compat/records.hpp"
#include "delivery_checkpoint.hpp"

namespace ghn {
namespace {
using namespace compat::records;

// Preserve the historic order in the public capabilities response. Unknown
// names get the ordinary constraints and still need separate delivery approval.
constexpr RecordContract contracts[] = {
    {.name = news, .pages = PageContract::published_article, .refreshable = true, .delivery = &delivery::publisher},
    {.name = official, .pages = PageContract::published_article, .delivery = &delivery::publisher},
    {.name = stream,
     .authors = AuthorScope::reviewed_platform,
     .withdrawals = Withdrawal::stream,
     .extension = RecordExtension::change_stream,
     .delivery = &delivery::stream},
    {.name = community, .authors = AuthorScope::reviewed_platform},
    {.name = video,
     .authors = AuthorScope::reviewed_platform,
     .extension = RecordExtension::channel_feed,
     .delivery = &delivery::video},
    {.name = channel,
     .authors = AuthorScope::platform,
     .extension = RecordExtension::channel_session,
     .delivery = &delivery::channel},
    {.name = forum, .pages = PageContract::discussion, .delivery = &delivery::conversation},
    {.name = activity, .extension = RecordExtension::activity, .delivery = &delivery::activity},
    {.name = posts, .extension = RecordExtension::owner_posts, .delivery = &delivery::owner_post},
    {.name = messages, .withdrawals = Withdrawal::mapped_api, .pages = PageContract::public_messages},
    {.name = board,
     .pages = PageContract::board,
     .queue = StandingQueue::disjoint_seeds,
     .delivery = &delivery::conversation},
    {.name = outlet, .pages = PageContract::article, .queue = StandingQueue::per_watch, .delivery = &delivery::article},
    {.name = calendar, .delivery = &delivery::article},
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
