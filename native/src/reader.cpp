#include "compat/records.hpp"
#include "compat/video.hpp"
#include "compat/posts.hpp"
#include "compat/records.hpp"
#include "compat/mtproto.hpp"
#include "reader.hpp"

#include <algorithm>
#include <set>

#include "ability_context.hpp"
#include "artifact_reader.hpp"
#include "registry.hpp"
#include "rows_reader.hpp"
#include "source_readers.hpp"
#include "util.hpp"

namespace ghn {

std::string http_validator_binding(const std::string& url, const std::string& etag,
                                   const std::string& modified, const std::string& observation) {
    if (etag.empty() && modified.empty()) return {};
    return sha256_hex(canonical_bytes(json::Array{url, etag, modified, sha256_hex(observation)}));
}

namespace {
template <class Reader>
std::unique_ptr<SiteReader> make() { return std::make_unique<Reader>(); }

template <void (Visit::*read_seed)(const Seed&)>
struct ProtocolReader final : SiteReader {
    void read(Visit& visit, const Seed& seed) override { (visit.*read_seed)(seed); }
};

using enum ReaderKind;
using enum Route;
constexpr Reader readers[] = {
    {"list", pages, listing, nullptr, ResearchInput::html}, {"feed", pages, listing, nullptr, ResearchInput::feed}, {"sitemap", pages, discovery, nullptr, ResearchInput::feed},
    {"item", pages, listing, nullptr, ResearchInput::html}, {"index", pages, listing},
    {"artifact", artifact, dedicated, make<artifacts::Reader>},
    {"records", rows, dedicated, make<DocumentReader>, ResearchInput::structured},
    {"api", rows, dedicated, make<ApiReader>, ResearchInput::structured},
    {compat::video::atom, rows, dedicated, make<ProtocolReader<&Visit::video_channel>>},
    {"video_channel", rows, dedicated, make<ProtocolReader<&Visit::video_channel>>},
    {"jetstream", stream, dedicated, make<ProtocolReader<&Visit::stream>>,
     ResearchInput::dedicated_only, {"jetstream", "recipe_requires_websocket_transport"}},
    {compat::records::channel, channel, dedicated, make<ProtocolReader<&Visit::channel>>,
     ResearchInput::dedicated_only, {compat::records::channel, compat::mtproto::worker_required, true}},
    {"owner_post", pages, site, make<ProtocolReader<&Visit::owner_post>>},
    {compat::posts::search, pages, site, make<ProtocolReader<&Visit::owner_post>>},
    {compat::posts::rss, pages, site, make<ProtocolReader<&Visit::owner_post>>},
    {compat::posts::section, pages, site, make<ProtocolReader<&Visit::owner_post>>},
    {"first_alert", rows, site, make<ProtocolReader<&Visit::alerts>>},
    {"ranked_html", rows, site, make<ProtocolReader<&Visit::ranked>>},
    {"search", pages, discovery, nullptr, ResearchInput::dedicated_only,
     {"search_seeds", "recipe_requires_search_worker", true}}, {"json", pages, listing, nullptr, ResearchInput::structured},
};

constexpr ReaderKind articles[] = {pages, forum};
constexpr ReaderKind illustrated[] = {pages, forum, rows};
constexpr ReaderKind discussions[] = {pages, rows};
constexpr AbilityRule abilities[] = {
    {Ability::revisit, "revisit", discover_revisits, articles,
     [](const Site& s) { return s.adaptive_revisit || !s.revisit_after_seconds.empty(); }, "set revisit_after_seconds or adaptive_revisit",
     [](const Seed&, const Reader& reader) -> const char* {
         return reader.route == Route::site ? "needs individually addressable pages or threads" : nullptr;
     }},
    {Ability::pictures, "pictures", capture_pictures, illustrated,
     [](const Site& s) { return s.media.capture; }, "set media.capture = true",
     [](const Seed& seed, const Reader& reader) -> const char* {
         if (reader.kind != ReaderKind::rows) return nullptr;
         if (!seed.records) return "needs a page, a forum with post items or mapped records";
         return seed.records->links_path.empty() ? "on rows needs records.links_path pointing to an array of media URLs" : nullptr;
     }},
    {Ability::comments, "comments", collect_comments, discussions,
     [](const Site& s) {
         return s.publisher_comments.has_value() || (s.owner_post && s.owner_post->comments) ||
             std::any_of(s.seeds.begin(), s.seeds.end(), [](const Seed& seed) {
                 return seed.video_channel && seed.video_channel->comments;
             });
     }, "configure a comment mapping for the reader"},
};
static_assert(std::is_sorted(std::begin(abilities), std::end(abilities),
    [](const auto& a, const auto& b) { return a.stage() < b.stage(); }));
}  // namespace

std::span<const Reader> reader_registry() { return readers; }

const Reader* reader_for(std::string_view seed) {
    for (const auto& reader : readers) if (reader.seed == seed) return &reader;
    return nullptr;
}

const Reader* reader_for(const Site& mapping, const Seed& seed) {
    if (!mapping.message_rows) return reader_for(seed.kind);
    static constexpr Reader flat{"message_rows", rows, listing};
    static constexpr Reader paginated{"message_rows", rows, Route::site, make<ProtocolReader<&Visit::messages>>};
    return mapping.message_rows->next.empty() ? &flat : &paginated;
}

bool seed_kind_native(const std::string& kind) { return reader_for(kind) != nullptr; }

const std::vector<std::string>& seed_kinds() {
    static const auto names = [] {
        std::vector<std::string> result;
        for (const auto& reader : readers) result.emplace_back(reader.seed);
        return result;
    }();
    return names;
}

std::span<const AbilityRule> ability_registry() { return abilities; }

AbilityPlan plan_abilities(const Site& s, const std::vector<std::string>* selected) {
    std::set<std::string> pending;
    const auto fail = [&](const std::string& reason) { throw SpecError(s.site_id + ".abilities: " + reason); };
    if (selected) {
        for (const auto& name : *selected)
            if (!pending.insert(name).second) fail("duplicate ability '" + name + "'");
    }
    for (const auto& name : pending)
        if (std::none_of(std::begin(abilities), std::end(abilities), [&](const auto& a) { return name == a.name; }))
            fail("unknown ability '" + name + "'");
    AbilityPlan result;
    for (const auto& rule : abilities) {
        const bool configured = rule.configured(s);
        if (selected) {
            if (!pending.erase(rule.name)) {
                if (configured) fail(std::string("settings for unlisted ability '") + rule.name + "'");
                continue;
            }
            const char* reason = s.conversation ? "does not fit forum. Replies are already collected as posts" :
                                                  "does not fit these seeds";
            const bool fits = std::any_of(s.seeds.begin(), s.seeds.end(), [&](const Seed& seed) {
                const auto* reader = reader_for(seed.kind);
                if (!reader) return false;
                const auto type = s.conversation ? ReaderKind::forum : reader->kind;
                if (std::find(rule.readers.begin(), rule.readers.end(), type) == rule.readers.end()) return false;
                if (rule.missing_input) {
                    if (const auto* missing = rule.missing_input(seed, *reader)) {
                        reason = missing;
                        return false;
                    }
                }
                return true;
            });
            if (!fits) fail(std::string("'") + rule.name + "' " + reason);
            if (!configured) fail(std::string("'") + rule.name + "' requires settings. Please " + rule.requires_setting);
        }
        if (configured) result.ordered.push_back(&rule);
    }
    return result;
}

bool Visit::read_site() {
    if (site.seeds.empty()) return false;
    const auto& seed = site.seeds.front();
    const auto* reader = reader_for(site, seed);
    if (reader && reader->route == Route::site) reader->create()->read(*this, seed);
    else return false;
    return true;
}

void Visit::read_seeds() {
    std::map<std::string, std::unique_ptr<SiteReader>> readers;
    for (const auto& seed : site.seeds) {
        if (stopped()) break;
        const auto* descriptor = reader_for(site, seed);
        if (!descriptor || descriptor->route != Route::dedicated) continue;
        auto& reader = readers[seed.kind];
        if (!reader) reader = descriptor->create();
        reader->read(*this, seed);
    }
}

void Visit::messages(const Seed&) { SourceReaders(runner_).read_message_pages(run_, site); }
void Visit::ranked(const Seed& seed) { SourceReaders(runner_).emit_ranked_chart(run_, site, seed); }
void Visit::alerts(const Seed&) { SourceReaders(runner_).emit_first_alert(run_, site); }
void Visit::owner_post(const Seed&) { SourceReaders(runner_).emit_owner_post(run_, site); }
void Visit::stream(const Seed& seed) { SourceReaders(runner_).emit_atproto_stream(run_, site, seed); }
void Visit::channel(const Seed& seed) { SourceReaders(runner_).emit_mtproto_channels(run_, site, seed); }
void Visit::video_channel(const Seed& seed) {
    int emitted = 0;
    int batches = seed.video_channel->enrichment ? seed.video_channel->enrichment->batches_per_run : 0;
    if (batches) SourceReaders(runner_).emit_channel_backlog(run_, site, *seed.video_channel, emitted, batches);
    if (emitted < site.max_items_per_run) SourceReaders(runner_).emit_channel_feed(run_, site, seed, emitted, batches);
}

}  // namespace ghn
