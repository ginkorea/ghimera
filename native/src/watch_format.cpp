#include "watch_format.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>

#include "compat/posts.hpp"
#include "compat/records.hpp"
#include "compat/video.hpp"
#include "forum.hpp"
#include "registry.hpp"
#include "strict.hpp"
#include "util.hpp"

namespace ghn::watch_format {
namespace {
using json::Value;
using strict::refuse;

struct Name {
    const char* current;
    const char* original;
};

constexpr Name protocols[] = {
    {"atproto_stream", "jetstream"},
    {"mtproto_channels", compat::records::channel},
    {"atom_channel", compat::video::atom},
};
constexpr Name discovery[] = {
    {"search", compat::posts::search},
    {"section", compat::posts::section},
    {"feed", compat::posts::rss},
};

void move_to(Value& from, const std::string& key, Value& to, const std::string& field, const std::string& path) {
    auto* value = from.find(key);
    if (!value) return;
    if (to.has(field)) refuse(path + "." + key, "conflicts with " + field + ". Supply only one mapping");
    auto taken = std::move(*value);
    from.erase(key);
    to.set(field, std::move(taken));
}

void rename(Value& table, const std::string& key, const std::string& field, const std::string& path) {
    move_to(table, key, table, field, path);
}

std::string_view family(ReaderKind kind) {
    switch (kind) {
    case ReaderKind::pages:
        return "pages";
    case ReaderKind::forum:
        return "forum";
    case ReaderKind::rows:
        return "rows";
    case ReaderKind::stream:
        return "stream";
    case ReaderKind::channel:
        return "channel";
    case ReaderKind::artifact:
        return "artifact";
    }
    throw SpecError("unregistered collector family");
}

// An explicit collector is an assertion about the actual reader. It can
// never override the dispatch selected by validated seeds and mappings.
std::string_view collector(const Site& site) {
    if (site.thread) return "forum";
    if (site.conversation) {
        const auto* board = board_dialect(site.conversation->dialect);
        return board && board->layout == ForumLayout::numbered_board ? "numbered_board" : "bbs_article";
    }
    if (site.owner_post) return "owner_post";
    const auto kind = [&](const Seed& seed) -> std::string_view {
        if (seed.video_channel) return "video_channel";
        if (seed.atproto_stream) return "atproto_stream";
        if (seed.mtproto) return "mtproto_channels";
        return family(reader_for(site, seed)->kind);
    };
    const auto first = kind(site.seeds.front());
    for (const auto& seed : site.seeds)
        if (kind(seed) != first) return "mixed";
    return first;
}

void expand_seed(Value& seed, bool scoped_post, const std::string& path) {
    for (const auto& [current, original] : protocols) {
        if (seed.str("kind") != current) continue;
        seed.set("kind", original);
        rename(seed, current, original, path);
        return;
    }
    if (!scoped_post || seed.str("kind") != "owner_post") return;
    strict::Model authored(seed, path);
    const auto route = authored.literal("discovery", "section", {"search", "feed", "section"});
    seed.erase("discovery");
    for (const auto& [current, original] : discovery)
        if (route == current) seed.set("kind", original);
    if (route == "search") rename(seed, "query", compat::posts::query, path);
}

void group_seed(Value& seed, const std::string& path) {
    for (const auto& [current, original] : protocols) {
        if (seed.str("kind") != original) continue;
        seed.set("kind", current);
        rename(seed, original, current, path);
        return;
    }
    for (const auto& [current, original] : discovery) {
        if (seed.str("kind") != original) continue;
        seed.set("kind", "owner_post");
        seed.set("discovery", current);
        rename(seed, compat::posts::query, "query", path);
        return;
    }
}

void expand_site(Value& site, const std::string& path, bool all_editions) {
    site.erase("collector");
    rename(site, "pages", "extraction", path);
    if (auto* revisit = site.find("revisit")) {
        if (!revisit->is_object() || !revisit->size()) refuse(path + ".revisit", "set after_seconds or adaptive");
        auto settings = std::move(*revisit);
        site.erase("revisit");
        move_to(settings, "after_seconds", site, "revisit_after_seconds", path);
        move_to(settings, "adaptive", site, "adaptive_revisit", path);
        if (settings.size()) refuse(path + ".revisit." + settings.members().front().first, "unknown revisit option");
    }
    if (site.has("pictures")) {
        auto media = Value::object();
        media.set("capture", true);
        move_to(site, "pictures", media, "pictures", path);
        if (site.has("media")) refuse(path + ".pictures", "use media.pictures for a custom capture policy");
        site.set("media", std::move(media));
    }
    if (auto* comments = site.find("comments")) {
        rename(*comments, "id", "id_attribute", path + ".comments");
        if (all_editions || site.str("page_identity") == "discovery_url")
            rename(site, "comments", "publisher_comments", path);
    }
    if (const auto* post = site.find("owner_post"); post && post->has("kind"))
        rename(site, "owner_post", compat::posts::field, path);
    if (auto* seeds = site.find("seeds"); seeds && seeds->is_array())
        for (auto& seed : seeds->as_array())
            expand_seed(seed, site.has(compat::posts::field), path + ".seeds");
}

void group_site(Value& site, const Site& effective) {
    const auto& id = effective.site_id;
    site.set("collector", std::string(collector(effective)));
    rename(site, "extraction", "pages", id);
    rename(site, "publisher_comments", "comments", id);
    rename(site, compat::posts::field, "owner_post", id);
    auto revisit = Value::object();
    move_to(site, "revisit_after_seconds", revisit, "after_seconds", id);
    move_to(site, "adaptive_revisit", revisit, "adaptive", id);
    if (revisit.size()) site.set("revisit", std::move(revisit));
    if (auto* media = site.find("media");
        media && media->size() == 2 && media->has("pictures") && media->has("capture")) {
        auto settings = std::move(*media);
        site.erase("media");
        move_to(settings, "pictures", site, "pictures", id);
    }
    for (auto& seed : site.find("seeds")->as_array())
        group_seed(seed, id);
}
}  // namespace

Value expand(const Value& watch) {
    if (watch.str("schema") != schema) return watch;
    auto recipe = watch;
    strict::Model authored(watch, "watch");
    const auto basis = authored.literal("basis", "ghimera.watch/2", {"ghimera.watch/1", "ghimera.watch/2"});
    recipe.set("schema", basis);
    recipe.erase("basis");
    rename(recipe, "owner_post_max_items", compat::posts::max_items, "watch");
    rename(recipe, "stream_shards", "jetstream_shards", "watch");
    auto* sites = recipe.find("sites");
    if (!sites || !sites->is_array()) refuse("watch.sites", "supply an array of sites");
    const auto* legacy = watch.find("publisher_articles");
    const bool editions = legacy && legacy->is_bool() && legacy->as_bool();
    std::optional<Value> shared;
    size_t copies = 0;
    for (auto& site : sites->as_array()) {
        if (!site.is_object()) refuse("watch.sites", "expected a table per site");
        const auto path = "sites." + site.str("site_id");
        expand_site(site, path, editions);
        const bool scoped_duplicates = site.has("duplicates");
        if (auto* duplicates = site.find("duplicates")) {
            if (recipe.has("duplicates") || (shared && canonical_bytes(*shared) != canonical_bytes(*duplicates)))
                refuse(path + ".duplicates", "use one watch-wide policy or the same rules on all sites");
            shared = std::move(*duplicates);
            site.erase("duplicates");
            ++copies;
        }
        if (auto* selected = site.find("abilities"); selected && selected->is_array()) {
            const auto count = std::erase(selected->as_array(), Value("duplicates"));
            if (!count && scoped_duplicates) refuse(path + ".abilities", "settings for unlisted ability 'duplicates'");
            if (count > 1) refuse(path + ".abilities", "duplicate ability 'duplicates'");
            if (count && !recipe.has("duplicates") && !shared)
                refuse(path + ".abilities", "'duplicates' requires a duplicates policy");
        }
    }
    if (shared) {
        if (copies != sites->size()) refuse("sites.duplicates", "all sites in the watch must agree on the policy");
        recipe.set("duplicates", std::move(*shared));
    }
    return recipe;
}

void check_collectors(const Value& written, const Spec& effective) {
    const auto& sites = written.find("sites")->as_array();
    for (size_t i = 0; i < sites.size(); ++i) {
        const auto& site = effective.sites.at(i);
        const auto expected = collector(site);
        if (sites[i].has("collector") && sites[i].str("collector") != expected)
            refuse(site.site_id + ".collector",
                   "the configured seeds and mappings require '" + std::string(expected) + "'");
    }
}

Value convert(const std::string& input, const std::string& output) {
    constexpr size_t max_bytes = 1'000'000;
    if (!std::filesystem::is_regular_file(input) || std::filesystem::file_size(input) > max_bytes)
        refuse("convert-watch", "select a local watch file of up to one megabyte");
    const auto text = read_file(input);
    if (text.size() > max_bytes) refuse("convert-watch", "input exceeds the one megabyte watch limit");
    auto watch = toml_to_json(text);
    if (watch.str("schema") == schema) refuse("convert-watch", "already watch/3");
    const auto original = spec_from_value(watch);
    watch.set("schema", schema);
    if (original.schema == "ghimera.watch/1") watch.set("basis", original.schema);
    rename(watch, compat::posts::max_items, "owner_post_max_items", "watch");
    rename(watch, "jetstream_shards", "stream_shards", "watch");
    auto& sites = watch.find("sites")->as_array();
    for (size_t i = 0; i < sites.size(); ++i)
        group_site(sites[i], original.sites.at(i));

    const auto bytes = watch_toml(watch);
    if (bytes.size() > max_bytes) refuse("convert-watch", "output exceeds the one megabyte watch limit");
    const auto verified = load_spec_toml(bytes);
    if (verified.digest != original.digest ||
        canonical_bytes(verified.canonical_value) != canonical_bytes(original.canonical_value))
        refuse("convert-watch", "effective settings changed. Keep the original watch");
    if (!create_exclusive(output, bytes)) refuse("convert-watch", "choose a new output path");
    auto receipt = Value::object();
    receipt.set("schema", schema);
    receipt.set("basis", original.schema);
    receipt.set("sites", sites.size());
    receipt.set("digest", original.digest);
    receipt.set("sha256", sha256_hex(bytes));
    return receipt;
}
}  // namespace ghn::watch_format
