#include "compat/external.hpp"
#include "compat/video.hpp"
#include "video_channel.hpp"

#include <charconv>
#include <memory>
#include <mutex>
#include <set>

#include <libxml/parser.h>
#include <libxml/tree.h>

#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"
#include "names.hpp"

namespace ghn {
namespace {

constexpr auto atom = "http://www.w3.org/2005/Atom";
constexpr auto field_namespace = compat::video::field_namespace;
constexpr auto media = compat::external::media_namespace;

bool is_element(xmlNode* node, const char* ns, const char* name) {
    return node && node->type == XML_ELEMENT_NODE && node->ns && xmlStrEqual(node->ns->href, BAD_CAST ns) &&
           xmlStrEqual(node->name, BAD_CAST name);
}

xmlNode* child(xmlNode* node, const char* ns, const char* name) {
    for (auto* element = node ? node->children : nullptr; element; element = element->next)
        if (is_element(element, ns, name)) return element;
    return nullptr;
}

std::string owned_text(xmlChar* value) {
    if (!value) return {};
    std::unique_ptr<xmlChar, decltype(xmlFree)> held(value, xmlFree);
    return reinterpret_cast<const char*>(held.get());
}

std::string field(xmlNode* node, const char* ns, const char* name) {
    auto* element = child(node, ns, name);
    return element ? owned_text(xmlNodeGetContent(element)) : "";
}

std::optional<int64_t> view_count(const std::string& text) {
    int64_t count = 0;
    const auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, count);
    if (result.ec != std::errc() || result.ptr != end || count < 0) return std::nullopt;
    return count;
}

std::optional<int64_t> count(const json::Value& value, const char* name) {
    const auto* found = value.find(name);
    if (found && found->is_int() && found->as_int() >= 0) return found->as_int();
    return view_count(value.str(name));
}

const json::Value& object_field(const json::Value& value, const char* name) {
    static const auto empty = json::Value::object();
    const auto* found = value.find(name);
    return found && found->is_object() ? *found : empty;
}

bool comment_id(const std::string& value) {
    static const Regex valid("\\A[A-Za-z0-9_.-]{1,256}\\z");
    return valid.search(value).has_value();
}

EventRecord video_record(const VideoChannelRecipe& recipe, const std::string& video, const std::string& author) {
    EventRecord item;
    const auto& layout = recipe.layout;
    item.item_id = item.key = layout ? recipe.identity() + "/" + video : video;
    const auto video_url = layout ? replace_all(layout->video_path, "{video}", video) : "/watch?v=" + video;
    const auto channel_url =
        layout ? replace_all(layout->channel_path, "{channel}", recipe.channel_id) : "/channel/" + recipe.channel_id;
    item.url = url_join(recipe.canonical_origin, video_url);
    item.author = json::Value::object();
    item.author.set("id", recipe.channel_id);
    item.author.set("scope", layout ? url_host(recipe.canonical_origin) : compat::video::scope);
    item.thread = json::Value::object();
    item.thread.set("post_id", item.item_id);
    item.thread.set("post_kind", "video");
    item.community = json::Value::object();
    item.community.set("id", recipe.channel_id);
    item.community.set("kind", "channel");
    item.community.set("url", url_join(recipe.canonical_origin, channel_url));
    if (auto name = py_strip(author); !name.empty()) {
        item.author.set("name", name);
        item.community.set("name", name);
    }
    item.media = json::Value::object();
    item.media.set("id", video);
    item.media.set("url", item.url);
    item.media.set("kind", "video");
    item.collected_via = "watchlist";
    return item;
}

std::optional<double> video_duration(const std::string& duration) {
    static const Regex pattern("\\AP(?:([0-9]{1,9})D)?(?:T(?:([0-9]{1,9})H)?(?:([0-9]{1,9})M)?(?:([0-9]{1,9})S)?)?\\z");
    const auto found = pattern.search(duration);
    if (!found) return std::nullopt;
    return view_count(found->group(1)).value_or(0) * 86400.0 + view_count(found->group(2)).value_or(0) * 3600.0 +
           view_count(found->group(3)).value_or(0) * 60.0 + view_count(found->group(4)).value_or(0);
}

std::optional<EventRecord> channel_comment(const json::Value& comment, const VideoChannelRecipe& recipe,
                                           const std::string& video, const std::string& channel_name,
                                           const std::string& parent, const json::Value* thread = nullptr) {
    const auto id = comment.str("id");
    const auto& snippet = object_field(comment, "snippet");
    const auto stated_parent = snippet.str("parentId");
    const auto stated_video = snippet.str("videoId");
    if (!comment_id(id) || (!stated_video.empty() && stated_video != video) ||
        (!stated_parent.empty() && stated_parent != parent) || id == parent || id == video)
        return std::nullopt;
    auto body = snippet.str("textOriginal");
    if (body.empty()) body = snippet.str("textDisplay");
    const auto author = object_field(snippet, "authorChannelId").str("value");
    const auto handle = snippet.str("authorDisplayName");
    if (py_strip(body).empty() || (py_strip(author).empty() && py_strip(handle).empty())) return std::nullopt;

    EventRecord item;
    item.item_id = item.key = id;
    item.url = url_join(recipe.canonical_origin, "/watch?v=" + video + "&lc=" + id);
    item.body = body;
    item.revision = snippet.str("updatedAt");
    item.published = parse_date(snippet.str("publishedAt"), "UTC");
    item.author = json::Value::object();
    item.author.set("scope", compat::video::scope);
    if (!py_strip(author).empty()) item.author.set("id", author);
    if (!py_strip(handle).empty()) item.author.set("handle", handle);
    item.thread = json::Value::object();
    item.thread.set("post_id", id);
    item.thread.set("parent_id", parent);
    item.thread.set("root_id", video);
    item.thread.set("post_kind", "reply");
    item.community = json::Value::object();
    item.community.set("id", recipe.channel_id);
    item.community.set("kind", "channel");
    item.community.set("url", url_join(recipe.canonical_origin, "/channel/" + recipe.channel_id));
    if (!channel_name.empty()) item.community.set("name", channel_name);
    item.engagement = json::Value::object();
    if (const auto likes = count(snippet, "likeCount")) item.engagement.set("likes", *likes);
    if (thread)
        if (const auto replies = count(object_field(*thread, "snippet"), "totalReplyCount"))
            item.engagement.set("replies", *replies);
    item.collected_via = "comments";
    item.links = plain_http_links(body);
    item.provider = thread ? *thread : comment;
    if (thread) item.provider.erase("replies");
    return item;
}

}  // namespace

ChannelFeed channel_feed_records(const std::string& bytes, const VideoChannelRecipe& recipe) {
    static std::once_flag libxml;
    std::call_once(libxml, [] { xmlInitParser(); });
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        xmlReadMemory(bytes.data(), static_cast<int>(bytes.size()), nullptr, "UTF-8",
                      XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING),
        xmlFreeDoc);
    if (!doc || doc->intSubset || doc->extSubset)
        throw std::invalid_argument("video channel feed is not ordinary Atom XML");
    auto* root = xmlDocGetRootElement(doc.get());
    if (!is_element(root, atom, "feed")) throw std::invalid_argument("video channel feed is not Atom");
    const auto& layout = recipe.layout;
    const auto* ns = layout ? layout->field_namespace.c_str() : field_namespace;
    const auto* channel_field = layout ? layout->channel_field.c_str() : "channelId";
    const auto* video_field = layout ? layout->video_field.c_str() : "videoId";
    const auto feed_channel = py_strip(field(root, ns, channel_field));
    if (!feed_channel.empty() && feed_channel != recipe.channel_id)
        throw std::invalid_argument("video channel feed does not match the configured channel");

    static const Regex id("\\A[A-Za-z0-9_-]{1,128}\\z");
    ChannelFeed feed;
    std::set<std::string> seen;
    for (auto* entry = root->children; entry; entry = entry->next) {
        if (!is_element(entry, atom, "entry")) continue;
        const auto video = py_strip(field(entry, ns, video_field));
        const auto entry_channel = py_strip(field(entry, ns, channel_field));
        if (layout && feed_channel.empty() && entry_channel.empty())
            throw std::invalid_argument("video channel identity missing for configured XML namespace");
        if (!id.search(video)) {
            ++feed.malformed_ids;
            continue;
        }
        if (!entry_channel.empty() && entry_channel != recipe.channel_id) {
            ++feed.other_channels;
            continue;
        }
        if (!seen.insert(video).second) {
            ++feed.repeated_ids;
            continue;
        }
        const auto title = field(entry, atom, "title");
        const auto published = field(entry, atom, "published");
        auto* group = child(entry, media, "group");
        auto* stats = child(child(group, media, "community"), media, "statistics");
        const auto views = stats ? owned_text(xmlGetProp(stats, BAD_CAST "views")) : "";
        const auto author = field(child(entry, atom, "author"), atom, "name");
        auto description = field(group, media, "description");
        if (layout && description.empty()) description = field(entry, atom, "summary");
        const auto updated = field(entry, atom, "updated");

        auto item = video_record(recipe, video, author);
        item.title = py_strip(title);
        item.body = py_strip(description);
        item.published = parse_date(published, "UTC");
        if (const auto count = view_count(views)) {
            item.engagement = json::Value::object();
            item.engagement.set("views", *count);
        }
        item.links = plain_http_links(item.body);
        item.provider = json::Value::object();
        item.provider.set("kind", layout ? "video_channel" : compat::video::entry);
        item.provider.set("video_id", video);
        item.provider.set("channel_id", entry_channel);
        item.provider.set("title", title);
        item.provider.set("published", published);
        item.provider.set("updated", updated);
        item.provider.set("author", author);
        item.provider.set("description", description);
        item.provider.set("views", views);
        feed.rows.push_back(std::move(item));
    }
    return feed;
}

json::Value video_channel_profile(const json::Value& row) {
    auto profile = json::Value::object();
    const auto country = py_strip(object_field(row, "snippet").str("country"));
    static const Regex country_code("\\A[A-Z]{2}\\z");
    if (country_code.search(country)) profile.set("country", country);
    const auto& statistics = object_field(row, "statistics");
    const auto* hidden = statistics.find("hiddenSubscriberCount");
    if (!(hidden && hidden->is_bool() && hidden->as_bool()))
        if (const auto subscribers = count(statistics, "subscriberCount")) profile.set("subscribers", *subscribers);
    return profile;
}

std::optional<EventRecord> channel_video_record(const json::Value& row, const json::Value& channel,
                                                const VideoChannelRecipe& recipe) {
    const auto id = row.str("id");
    const auto& snippet = object_field(row, "snippet");
    if (id.empty() || snippet.str("channelId") != recipe.channel_id) return std::nullopt;
    auto item = video_record(recipe, id, snippet.str("channelTitle"));
    item.title = py_strip(snippet.str("title"));
    item.body = py_strip(snippet.str("description"));
    item.published = parse_date(snippet.str("publishedAt"), "UTC");
    item.links = plain_http_links(item.body);
    item.revision = compat::video::video_read;
    static const Regex bcp47("\\A[A-Za-z]{2,3}(?:-[A-Za-z0-9]{1,8})*\\z");
    for (const auto* field : {"defaultAudioLanguage", "defaultLanguage"}) {
        auto language = snippet.str(field);
        if (bcp47.search(language)) {
            item.language = std::move(language);
            break;
        }
    }
    const auto& statistics = object_field(row, "statistics");
    item.engagement = json::Value::object();
    for (const auto& [from, to] :
         {std::pair{"viewCount", "views"}, {"likeCount", "likes"}, {"commentCount", "replies"}})
        if (const auto number = count(statistics, from)) item.engagement.set(to, *number);
    if (const auto country = channel.str("country"); !country.empty()) item.author.set("location_text", country);
    if (const auto* subscribers = channel.find("subscribers")) {
        item.author.set("followers", *subscribers);
        item.reach = json::Value::object();
        item.reach.set("basis", "subscribers");
        item.reach.set("value", *subscribers);
    }
    const auto& location = object_field(object_field(row, "recordingDetails"), "location");
    const auto* latitude = location.find("latitude");
    const auto* longitude = location.find("longitude");
    if (latitude && latitude->is_number() && latitude->as_number() >= -90 && latitude->as_number() <= 90 && longitude &&
        longitude->is_number() && longitude->as_number() >= -180 && longitude->as_number() <= 180) {
        item.place = json::Value::object();
        item.place.set("lat", *latitude);
        item.place.set("lon", *longitude);
    }
    const auto duration = video_duration(object_field(row, "contentDetails").str("duration"));
    if (duration) item.media.set("duration_s", *duration);
    const auto live = snippet.str("liveBroadcastContent");
    if (live == "live" || live == "upcoming")
        item.media.set("has_audio", false);
    else if (duration.value_or(0) > 0)
        item.media.set("has_audio", true);
    item.provider = row;
    return item;
}

std::string channel_video_signature(const EventRecord& atom) {
    return sha256_hex(
        canonical_bytes(json::Array{atom.url, atom.title, atom.body, atom.author,
                                    atom.published ? atom.published->iso : "", atom.provider.str("updated")}));
}

std::string channel_video_scope(const Spec& spec, const VideoChannelRecipe& recipe) {
    return sha256_hex(spec.watch_id + "\n" + recipe.identity());
}

std::string video_channel_cache_scope(const VideoChannelRecipe::VideoRecipe& recipe) {
    return sha256_hex(recipe.channels_url + "\n" + recipe.terms_decision + "\n" + recipe.api.quota_scope + "\n");
}

std::string video_legacy_fingerprint(const EventRecord& item) {
    if (item.collected_via == "comments") return compat::video::legacy_comment + sha256_hex(item.revision);
    const bool api = item.revision == compat::video::video_read;
    const auto& text = api ? object_field(item.provider, "snippet") : item.provider;
    auto legacy = json::Value::object();
    legacy.set("schema", format_name("external-item/1"));
    legacy.set("record_source", compat::video::scope);
    legacy.set("item_id", item.item_id);
    legacy.set("url", item.url);
    legacy.set("title", text.str("title"));
    legacy.set("text", text.str("description"));
    legacy.set("language", item.language);
    legacy.set("published_at", text.str(api ? "publishedAt" : "published"));
    legacy.set("collected_via", item.collected_via);
    legacy.set("provider_record", item.provider);
    for (const auto& [name, value] : {std::pair{"author", &item.author},
                                      {"thread", &item.thread},
                                      {"engagement", &item.engagement},
                                      {"reach", &item.reach},
                                      {"place", &item.place},
                                      {"community", &item.community},
                                      {"media", &item.media}})
        if (!value->is_null()) legacy.set(name, *value);
    return compat::video::legacy_video + sha256_hex(canonical_bytes(legacy));
}

json::Value video_delivery_checkpoint(const json::Value& wire) {
    const auto& watch = object_field(wire, "watch");
    const auto& provider = object_field(wire, "provider_record");
    const auto& community = object_field(wire, "community");
    const auto phase = watch.str("extraction");
    if (phase != compat::video::atom && phase != compat::video::videos && phase != compat::video::comments) return {};
    auto checkpoint = json::Value::object();
    checkpoint.set("watch", watch.str("watch_id"));
    checkpoint.set("version", wire.integer("version"));
    checkpoint.set("channel", community.str("id"));
    checkpoint.set("channel_title", community.str("name"));
    const auto id = wire.str("item_id");
    if (phase == compat::video::comments) {
        const auto& snippet = object_field(provider, "snippet");
        const auto& top = object_field(snippet, "topLevelComment");
        checkpoint.set("key", compat::video::comment_key + id);
        checkpoint.set("video", object_field(wire, "thread").str("root_id"));
        checkpoint.set("updated",
                       top.size() ? object_field(top, "snippet").str("updatedAt") : snippet.str("updatedAt"));
    } else {
        EventRecord item;
        item.item_id = id;
        item.url = wire.str("url");
        item.collected_via = wire.str("collected_via");
        item.revision = phase == compat::video::videos ? compat::video::video_read : "";
        if (phase == compat::video::videos) {
            const auto& snippet = object_field(provider, "snippet");
            item.language = snippet.str("defaultAudioLanguage");
            if (item.language.empty()) item.language = snippet.str("defaultLanguage");
        }
        item.provider = provider;
        item.provider.erase("http");
        item.provider.erase("raw");
        for (auto [name, data] : {std::pair{"author", &item.author},
                                  {"thread", &item.thread},
                                  {"community", &item.community},
                                  {"engagement", &item.engagement},
                                  {"reach", &item.reach},
                                  {"place", &item.place},
                                  {"media", &item.media}})
            if (const auto* field = wire.find(name)) *data = *field;
        if (!item.engagement.is_null()) item.engagement.erase("captured_at");
        if (!item.reach.is_null()) item.reach.erase("captured_at");
        checkpoint.set("key", compat::video::item_key + id);
        checkpoint.set("video", id);
        checkpoint.set("digest", video_legacy_fingerprint(item).substr(sizeof(compat::video::legacy_video) - 1));
        checkpoint.set("published", wire.str("published_at"));
    }
    return checkpoint;
}

VideoCommentPage video_comment_page(const json::Value& document, const VideoChannelRecipe& recipe,
                                    const std::string& video, const std::string& channel_name,
                                    const std::string& parent) {
    const auto* items = document.find("items");
    if (!items || !items->is_array()) throw std::invalid_argument("video comments response has no items array");
    VideoCommentPage page;
    if (const auto* token = document.find("nextPageToken")) {
        if (!token->is_string() || token->as_string().size() > 2048)
            throw std::invalid_argument("invalid video page token");
        page.next = token->as_string();
    }
    for (const auto& row : items->as_array()) {
        if (!parent.empty()) {
            if (auto reply = channel_comment(row, recipe, video, channel_name, parent))
                page.items.push_back(std::move(*reply));
            continue;
        }
        const auto& snippet = object_field(row, "snippet");
        const auto stated_video = snippet.str("videoId");
        if (!stated_video.empty() && stated_video != video) continue;
        const auto& top = object_field(snippet, "topLevelComment");
        const auto top_id = top.str("id");
        if (!comment_id(top_id) || top_id == video) continue;
        if (auto root = channel_comment(top, recipe, video, channel_name, video, &row))
            page.items.push_back(std::move(*root));
        const auto* replies = object_field(row, "replies").find("comments");
        std::set<std::string> inline_ids;
        if (replies && replies->is_array()) {
            for (const auto& inline_row : replies->as_array()) {
                if (auto reply = channel_comment(inline_row, recipe, video, channel_name, top_id);
                    reply && inline_ids.insert(reply->item_id).second)
                    page.items.push_back(std::move(*reply));
            }
        }
        const auto total = count(snippet, "totalReplyCount").value_or(0);
        if (total > static_cast<int64_t>(inline_ids.size())) page.incomplete_parents.push_back(top_id);
    }
    return page;
}

std::string video_comment_scope(const Spec& spec, const Site& site, const VideoChannelRecipe& recipe) {
    return sha256_hex(spec.watch_id + "\n" + site.site_id + "\n" + recipe.channel_id);
}

json::Value video_comment_schedule(const VideoCommentsRecipe& recipe, const EventRecord& video, double now, bool known,
                                   bool mission) {
    if (known && !mission && (!video.published || now - video.published->epoch > recipe.backfill_seconds)) return {};
    auto times = json::Value::array();
    const double published = video.published && video.published->epoch <= now ? video.published->epoch : now;
    if (mission || published + recipe.offsets_seconds.front() <= now) times.push(now);
    if (!mission)
        for (int offset : recipe.offsets_seconds)
            if (published + offset > now) times.push(published + offset);
    auto visit = json::Value::object();
    visit.set("times", std::move(times));
    visit.set("channel_name", video.community.str("name"));
    visit.set("progress", json::Value::object());
    return visit;
}

}  // namespace ghn
