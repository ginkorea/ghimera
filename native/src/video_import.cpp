#include "compat/video.hpp"
#include "video_import.hpp"

#include <algorithm>
#include <climits>
#include <limits>
#include <map>
#include <set>

#include "item.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "url.hpp"
#include "util.hpp"
#include "video_channel.hpp"
#include "names.hpp"

namespace ghn {
namespace {

std::string writer_schema() {
    return format_name("external-collector-state/1");
}

const json::Value& object(const json::Value& value, const char* field, bool required = false) {
    static const auto empty = json::Value::object();
    const auto* found = value.find(field);
    if ((!found || found->is_null()) && !required) return empty;
    if (!found || !found->is_object())
        throw std::invalid_argument(std::string("invalid video snapshot field ") + field);
    return *found;
}

json::Value load(const std::string& body, const std::string& schema) {
    const auto value = json::parse(body);
    if (!value.is_object() || value.str("schema") != schema)
        throw std::invalid_argument("video snapshot requires " + schema);
    return value;
}

bool platform_id(const std::string& value, bool comment = false) {
    static const Regex video("\\A[A-Za-z0-9_-]{1,128}\\z");
    static const Regex replies("\\A[A-Za-z0-9_.-]{1,256}\\z");
    return (comment ? replies : video).search(value).has_value();
}

int version(const json::Value* value) {
    if (!value || !value->is_int() || value->as_int() < 1 || value->as_int() >= INT_MAX)
        throw std::invalid_argument("invalid video snapshot version");
    return static_cast<int>(value->as_int());
}

long long counter(const json::Value& row, const char* field) {
    const auto* value = row.find(field);
    if (!value) return 0;
    if (!value->is_int() || value->as_int() < 0 || value->as_int() > INT_MAX)
        throw std::invalid_argument(std::string("invalid video snapshot count ") + field);
    return value->as_int();
}

bool is_day(const std::string& day) {
    if (day.size() != 10) return false;
    const auto instant = parse_instant(day + "T00:00:00Z");
    return instant && utc_day(*instant) == day;
}

struct Channel {
    const VideoChannelRecipe& recipe;
    std::string video_scope, comment_scope, atom_checkpoint;
};

struct Cutover {
    std::string origin, quota_scope;
    std::map<std::string, Channel> channels;
};

Cutover prepare_recipe(const Spec& spec) {
    Cutover result;
    if (spec.output().extension != RecordExtension::channel_feed)
        throw std::invalid_argument("import requires a video recipe");
    for (const auto& site : spec.sites) {
        for (const auto& seed : site.seeds) {
            if (!seed.video_channel) continue;
            const auto& recipe = *seed.video_channel;
            auto origin = url_join(recipe.canonical_origin, "/");
            if (!result.origin.empty() && result.origin != origin)
                throw std::invalid_argument("imported channels must share their canonical origin");
            result.origin = std::move(origin);
            result.channels.emplace(
                recipe.channel_id,
                Channel{recipe, channel_video_scope(spec, recipe), video_comment_scope(spec, site, recipe),
                        sha256_hex(spec.watch_id + "\n" + spec.digest + "\n" + site.site_id + "\n" + seed.url)});
            for (const auto* api : {recipe.enrichment ? &recipe.enrichment->api : nullptr,
                                    recipe.comments ? &recipe.comments->api : nullptr}) {
                if (!api) continue;
                if (api->quota_timezone != "America/Los_Angeles" ||
                    (!result.quota_scope.empty() && result.quota_scope != api->quota_scope))
                    throw std::invalid_argument("the imported writer needs one Pacific API quota scope");
                result.quota_scope = api->quota_scope;
            }
        }
    }
    if (result.channels.empty() || result.quota_scope.empty())
        throw std::invalid_argument("import requires video channels and an API quota scope");
    return result;
}

void import_quota(const Cutover& recipe, const std::string& writer, const json::Value& days, State* state) {
    for (const auto& [day, entry] : days.members()) {
        if (!is_day(day) || !entry.is_object()) throw std::invalid_argument("invalid video quota day");
        const auto units = counter(entry, "units");
        const auto* exhausted = entry.find("exhausted_at");
        const bool hold = exhausted && !exhausted->is_null();
        if (hold && (!exhausted->is_string() || !parse_instant(exhausted->as_string())))
            throw std::invalid_argument("invalid video quota hold timestamp");
        if (!state) continue;
        const auto key = recipe.quota_scope + ":" + day;
        const auto source = key + ":" + writer;
        const auto previous = state->control_get(compat::video::imported_quota, source);
        const auto mark = std::to_string(units) + (hold ? ":held" : ":open");
        if (previous && *previous != mark)
            throw std::invalid_argument("this video writer's quota day was already imported differently");
        if (previous) continue;
        const auto before = state->control_get("api_quota_imported_units", key);
        const auto total = (before ? std::stoll(*before) : 0) + units;
        if (total > INT_MAX) throw std::invalid_argument("imported video quota exceeds the ledger range");
        state->control_set("api_quota_imported_units", key, std::to_string(total));
        state->control_set(compat::video::imported_quota, source, mark);
        if (hold) state->control_set("api_quota_holds", key, "1");
    }
}

void import_delivery_count(const std::string& writer, const json::Value& rows, bool comments, State* state) {
    const auto count = counter(rows, "written_today");
    const auto day = rows.str("day");
    if (day.empty() && count == 0) return;
    if (!is_day(day)) throw std::invalid_argument("invalid video delivery day");
    if (!state) return;
    const auto stream = comments ? "comments" : "videos";
    const auto key = writer + ":" + stream + ":" + day;
    if (const auto previous = state->control_get(compat::video::imported_delivery, key)) {
        if (*previous != std::to_string(count))
            throw std::invalid_argument("this video writer's delivery day was already imported differently");
        return;
    }
    std::string counter_id = kCollector;
    if (comments) counter_id += kVideoCommentQuotaSuffix;
    if (count > INT_MAX - state->written_on(compat::video::scope, counter_id, day))
        throw std::invalid_argument("imported video delivery count exceeds the ledger range");
    state->add_written(compat::video::scope, counter_id, day, static_cast<int>(count));
    state->control_set(compat::video::imported_delivery, key, std::to_string(count));
}

int import_profiles(const Cutover& recipe, const json::Value& channels, State* state) {
    int imported = 0;
    for (const auto& [id, row] : channels.members()) {
        const auto channel = recipe.channels.find(id);
        if (channel == recipe.channels.end() || !channel->second.recipe.enrichment) continue;
        const auto at = parse_instant(row.str("at"));
        if (!at) throw std::invalid_argument("invalid video channel cache timestamp");
        auto profile = json::Value::object();
        const auto country = row.str("country");
        static const Regex alpha2("\\A[A-Z]{2}\\z");
        if (!country.empty() && !alpha2.search(country)) throw std::invalid_argument("invalid video channel country");
        if (!country.empty()) profile.set("country", country);
        const auto* subscribers = row.find("subscribers");
        const auto* hidden = row.find("hidden");
        if (hidden && !hidden->is_bool()) throw std::invalid_argument("invalid video subscriber visibility");
        if (subscribers && !subscribers->is_null() && !(hidden && hidden->as_bool())) {
            if (!subscribers->is_int() || subscribers->as_int() < 0)
                throw std::invalid_argument("invalid video subscriber count");
            profile.set("subscribers", *subscribers);
        }
        ++imported;
        if (!state) continue;
        const auto key = video_channel_cache_scope(*channel->second.recipe.enrichment) + id;
        const auto held = state->control_get(compat::video::channels, key);
        if (held && json::parse(*held).find("fetched_at")->as_number() >= *at) continue;
        auto entry = json::Value::object();
        entry.set("fetched_at", *at);
        entry.set("profile", std::move(profile));
        state->control_set(compat::video::channels, key, json::dump(entry));
    }
    return imported;
}

void import_video_versions(const Spec& spec, const Cutover& recipe, const json::Value& versions, State* state,
                           double now) {
    static const Regex digest("\\A[0-9a-f]{64}\\z");
    for (const auto& [id, entry] : versions.members()) {
        const auto fingerprint = entry.str("digest");
        if (!platform_id(id) || !digest.search(fingerprint))
            throw std::invalid_argument("invalid channel video identity or digest");
        const auto seen = version(entry.find("version"));
        if (state)
            state->save_item(spec.watch_id, compat::video::item_key + id, id, url_join(recipe.origin, "/watch?v=" + id),
                             "", "", compat::video::legacy_video + fingerprint, seen, now, false, false);
    }
}

int import_video_work(const Cutover& recipe, const json::Value& cursor, const json::Value& pending,
                      const json::Value& versions, State* state, double now) {
    for (const auto& [id, entry] : pending.members()) {
        const auto found = recipe.channels.find(entry.str("channel_id"));
        if (!platform_id(id) || found == recipe.channels.end() || !found->second.recipe.enrichment)
            throw std::invalid_argument("pending channel video has no matching native enrichment route");
        if (state) state->import_channel_video(found->second.video_scope, id, now, false);
    }
    int enrolled = 0;
    std::set<std::string> seen;
    for (const auto& [id, channel] : recipe.channels) {
        const auto* watched = cursor.find(id);
        if (!watched) continue;
        if (!watched->is_array()) throw std::invalid_argument("invalid video feed cursor");
        for (const auto& video : watched->as_array()) {
            if (!video.is_string() || !platform_id(video.as_string()))
                throw std::invalid_argument("invalid video feed video ID");
            const auto& video_id = video.as_string();
            if (!versions.has(video_id) || pending.has(video_id) || !seen.insert(video_id).second) continue;
            ++enrolled;
            if (state) state->import_channel_video(channel.video_scope, video_id, -1, true);
        }
    }
    return enrolled;
}

int import_comment_work(const Spec& spec, const Cutover& recipe, const json::Value& visits, State* state, double now) {
    int comments = 0;
    std::set<std::string> seen;
    for (const auto& [video, entry] : visits.members()) {
        const auto found = recipe.channels.find(entry.str("channel_id"));
        const auto* due = entry.find("due");
        if (!platform_id(video) || !due || !due->is_array())
            throw std::invalid_argument("invalid video comment schedule");
        if (found == recipe.channels.end() || !found->second.recipe.comments) {
            if (!due->size()) continue;
            throw std::invalid_argument("pending video comment visit has no matching native comment route");
        }
        auto times = json::Value::array();
        double start = -1, previous = -1;
        for (const auto& time : due->as_array()) {
            const auto at = time.is_string() ? parse_instant(time.as_string()) : std::nullopt;
            if (!at || *at < 0 || *at < previous) throw std::invalid_argument("invalid video comment visit time");
            if (start < 0) start = *at;
            previous = *at;
            times.push(*at);
        }
        auto visit = json::Value::object();
        visit.set("times", std::move(times));
        visit.set("channel_name", entry.str("channel_title"));
        visit.set("progress", json::Value::object());
        if (state)
            state->queue_video_visit(found->second.comment_scope, video, start, start < 0 ? "{}" : json::dump(visit));
        for (const auto& [id, held] : object(entry, "seen").members()) {
            if (!platform_id(id, true) || !held.is_array() || held.size() != 2 ||
                !held.as_array().front().is_string() || !seen.insert(id).second)
                throw std::invalid_argument("invalid or repeated video comment checkpoint");
            const auto seen_version = version(&held.as_array().back());
            ++comments;
            if (state)
                state->save_item(spec.watch_id, compat::video::comment_key + id, id,
                                 url_join(recipe.origin, "/watch?v=" + video + "&lc=" + id), "", "",
                                 compat::video::legacy_comment + sha256_hex(held.as_array().front().as_string()),
                                 seen_version, now, false, false);
        }
    }
    return comments;
}

std::string snapshot_digest(const Spec& spec, const std::string& writer, const std::string& videos,
                            const std::string& comments, const std::string& quota) {
    return sha256_hex(spec.digest + "\n" + writer + "\n" + sha256_hex(videos) + "\n" + sha256_hex(comments) + "\n" +
                      sha256_hex(quota));
}

using ObjectRows = std::map<std::string, json::Value>;

json::Value as_object(ObjectRows rows) {
    auto object = json::Value::object();
    object.members().reserve(rows.size());
    for (auto& [key, value] : rows)
        object.members().emplace_back(key, std::move(value));
    return object;
}

struct Delivered {
    ObjectRows videos, video_versions;
    std::map<std::string, ObjectRows> comments;
    std::map<std::string, int64_t> versions;
};

Delivered acknowledged_items(const Spec& spec, State& state, const json::Value& video_cursor,
                             const json::Value& comment_cursor) {
    Delivered result;
    for (const auto& [id, row] : object(video_cursor, "_versions").members()) {
        result.versions.emplace(compat::video::item_key + id, row.integer("version"));
        result.video_versions.emplace(id, row);
    }
    for (const auto& [video, visit] : object(comment_cursor, "videos").members()) {
        for (const auto& [id, row] : object(visit, "seen").members()) {
            result.versions.emplace(compat::video::comment_key + id, row.as_array().back().as_int());
            result.comments[video].emplace(id, row);
        }
    }
    const auto kind = compat::video::positions + spec.watch_id;
    std::string after;
    for (;;) {
        const auto rows = state.control_list(kind, after);
        if (rows.empty()) break;
        for (const auto& [key, row] : rows) {
            const auto item = json::parse(row);
            const auto seen = version(item.find("version"));
            if (auto previous = result.versions.find(key);
                previous == result.versions.end() || previous->second < seen) {
                result.versions[key] = seen;
                if (starts_with(key, compat::video::comment_key)) {
                    const auto id = key.substr(sizeof(compat::video::comment_key) - 1);
                    result.comments[item.str("video")][id] = json::Array{item.str("updated"), seen};
                } else {
                    auto entry = json::Value::object();
                    entry.set("digest", item.str("digest"));
                    entry.set("version", seen);
                    result.video_versions[item.str("video")] = std::move(entry);
                    result.videos[item.str("video")] = item;
                }
            }
        }
        after = rows.back().first;
    }
    after.clear();
    for (;;) {
        const auto rows = state.item_versions(spec.watch_id, after, 1000);
        if (rows.empty()) break;
        for (const auto& [key, current] : rows) {
            auto seen = result.versions.find(key);
            if (seen == result.versions.end() || seen->second != current)
                throw std::runtime_error("native video items lack a matching acknowledged delivery checkpoint");
        }
        after = rows.back().first;
    }
    return result;
}

json::Value writer_state(json::Value cursor, State& state, double now, bool comments) {
    const auto day = utc_day(now);
    std::string counter_id = kCollector;
    if (comments) counter_id += kVideoCommentQuotaSuffix;
    auto writer = json::Value::object();
    writer.set("schema", writer_schema());
    writer.set("cursor", std::move(cursor));
    writer.set("day", day);
    writer.set("written_today", state.written_on(compat::video::scope, counter_id, day));
    return writer;
}

json::Value rollback_quota(const Cutover& recipe, json::Value quota, State& state, double now) {
    constexpr auto zone = "America/Los_Angeles";
    double local_now = now + zone_offset(zone, now);
    double midnight = *parse_instant(utc_day(local_now) + "T00:00:00Z");
    const auto& original = object(quota, "days", true);
    auto days = json::Value::object();
    for (int i = 13; i >= 0; --i) {
        const double local = midnight - i * 86400.0;
        const auto day = utc_day(local);
        const auto key = recipe.quota_scope + ":" + day;
        const auto native = state.control_get("api_quota_units", key);
        const auto imported = state.control_get("api_quota_imported_units", key);
        const auto hold = state.control_get("api_quota_holds", key);
        const auto* saved = original.find(day);
        if (!native && !imported && !hold && !saved) continue;
        auto entry = saved ? *saved : json::Value::object();
        const auto baseline = imported ? std::stoll(*imported) : counter(entry, "units");
        entry.set("units", baseline + (native ? std::stoll(*native) : 0));
        if (hold && entry.str("exhausted_at").empty()) {
            entry.set("exhausted_at", utc_iso(local_to_utc(zone, local)));
            entry.set("deferred_until", utc_iso(local_to_utc(zone, local + 86400)));
        }
        days.set(day, std::move(entry));
    }
    quota.set("days", std::move(days));
    return quota;
}

json::Value rollback_visit(const Channel& channel, const std::string& id, const State::VideoVisit& row,
                           const json::Value& saved, Delivered& delivered, double now) {
    auto native = json::parse(row.payload);
    const auto& progress = object(native, "progress");
    if (progress.has("body") || progress.integer("thread_pages") || progress.integer("reply_pages") ||
        !progress.str("thread_cursor").empty() || !progress.str("reply_cursor").empty())
        throw std::runtime_error("finish the in-flight native comment visit before exporting rollback state");
    auto visit = json::Value::object();
    const auto video = delivered.videos.find(row.video);
    visit.set("channel_id", id);
    visit.set("channel_title",
              native.str("channel_name", video == delivered.videos.end() ? saved.str("channel_title")
                                                                         : video->second.str("channel_title")));
    visit.set("published_at",
              video == delivered.videos.end() ? saved.str("published_at") : video->second.str("published"));
    visit.set("found_at", saved.str("found_at", utc_iso(now)));
    visit.set("errors", 0);
    auto due = json::Value::array();
    if (row.due >= 0) {
        if (!channel.recipe.comments) throw std::runtime_error("the pinned recipe lacks a pending comment route");
        const auto* times = native.find("times");
        if (!times || !times->is_array() || !times->size())
            throw std::runtime_error("native comment visit has an empty schedule");
        for (const auto& time : times->as_array())
            due.push(utc_iso(std::max(row.due, time.as_number())));
    }
    visit.set("due", std::move(due));
    auto seen = delivered.comments.find(row.video);
    visit.set("seen", row.due >= 0 && seen != delivered.comments.end() ? as_object(std::move(seen->second))
                                                                       : json::Value::object());
    return visit;
}

}  // namespace

json::Value import_video_state(const Spec& spec, const std::string& writer, const std::string& video_state,
                               const std::string& comment_state, const std::string& quota_state, State* state,
                               double now) {
    if (!platform_id(writer)) throw std::invalid_argument("invalid incumbent video writer name");
    const auto recipe = prepare_recipe(spec);
    const auto video = load(video_state, writer_schema());
    const auto quota = load(quota_state, format_name(compat::video::quota_schema));
    const auto comment = comment_state.empty() ? json::Value::object() : load(comment_state, writer_schema());
    const auto& cursor = object(video, "cursor");
    const auto& comment_cursor = object(comment, "cursor");
    if (comment_cursor.size() && comment_cursor.str("schema") != format_name(compat::video::comment_schema))
        throw std::invalid_argument("invalid video comment cursor schema");
    const auto& versions = object(cursor, "_versions");
    const auto& pending = object(cursor, "_api_pending");
    const auto& visits = object(comment_cursor, "videos");
    const auto& days = object(quota, "days", true);
    auto receipt = json::Value::object();
    receipt.set("schema", compat::video::import_receipt);
    receipt.set("snapshot_sha256", snapshot_digest(spec, writer, video_state, comment_state, quota_state));
    receipt.set("applied", state != nullptr);
    receipt.set("replayed", false);
    receipt.set("video_versions", versions.size());
    receipt.set("pending_videos", pending.size());
    receipt.set("comment_schedules", visits.size());
    receipt.set("quota_days", days.size());
    receipt.set("video_rows_written_today", video.str("day") == utc_day(now) ? counter(video, "written_today") : 0);
    receipt.set("comment_rows_written_today",
                comment.str("day") == utc_day(now) ? counter(comment, "written_today") : 0);
    auto run = [&] {
        if (state) {
            if (const auto previous = state->control_get(compat::video::imports, spec.watch_id)) {
                auto imported = json::parse(*previous);
                if (imported.str("snapshot_sha256") != receipt.str("snapshot_sha256"))
                    throw std::invalid_argument("this native watch already imported a different video snapshot");
                import_delivery_count(writer, video, false, state);
                import_delivery_count(writer, comment, true, state);
                receipt = std::move(imported);
                receipt.set("replayed", true);
                return;
            }
            if (state->has_items(spec.watch_id))
                throw std::invalid_argument("the native video watch already has items");
            for (const auto& [id, channel] : recipe.channels)
                if (state->has_video_work(channel.video_scope, channel.comment_scope))
                    throw std::invalid_argument("the native video watch already has pending work");
        }
        import_quota(recipe, writer, days, state);
        import_delivery_count(writer, video, false, state);
        import_delivery_count(writer, comment, true, state);
        import_video_versions(spec, recipe, versions, state, now);
        receipt.set("completed_videos", import_video_work(recipe, cursor, pending, versions, state, now));
        receipt.set("cached_channels", import_profiles(recipe, object(cursor, "_channels"), state));
        receipt.set("comment_versions", import_comment_work(spec, recipe, visits, state, now));
        if (state) state->control_set(compat::video::imports, spec.watch_id, json::dump(receipt));
    };
    if (state)
        state->transaction(run);
    else
        run();
    return receipt;
}

VideoRollback export_video_state(const Spec& spec, const std::string& writer, const std::string& video_state,
                                 const std::string& comment_state, const std::string& quota_state, State& state,
                                 double now) {
    if (!platform_id(writer)) throw std::invalid_argument("invalid incumbent video writer name");
    const auto recipe = prepare_recipe(spec);
    const auto imported = state.control_get(compat::video::imports, spec.watch_id);
    if (!imported || json::parse(*imported).str("snapshot_sha256") !=
                         snapshot_digest(spec, writer, video_state, comment_state, quota_state))
        throw std::invalid_argument("rollback requires the original incumbent snapshot and its pinned native recipe");
    if (state.has_pending_watch(compat::video::scope, spec.watch_id))
        throw std::runtime_error("settle the native video outbox before exporting rollback state");
    auto video = load(video_state, writer_schema());
    const auto comment = comment_state.empty() ? json::Value::object() : load(comment_state, writer_schema());
    auto quota = load(quota_state, format_name(compat::video::quota_schema));
    auto video_cursor = object(video, "cursor");
    auto comment_cursor = object(comment, "cursor");
    const auto& original_visits = object(comment_cursor, "videos");
    ObjectRows original_pending;
    for (const auto& [id, job] : object(video_cursor, "_api_pending").members())
        original_pending.emplace(id, job);
    auto delivered = acknowledged_items(spec, state, video_cursor, comment_cursor);
    auto channels = object(video_cursor, "_channels");
    ObjectRows pending, visits;
    for (const auto& [id, visit] : original_visits.members())
        visits.emplace(id, visit);
    for (const auto& [id, channel] : recipe.channels) {
        const auto atom = state.control_get(compat::video::atom_pending, channel.atom_checkpoint);
        if (atom && json::parse(*atom).has("body"))
            throw std::runtime_error("finish the saved Atom page before exporting rollback state");
        if (const auto window = state.control_get(compat::video::atom_window, channel.video_scope))
            video_cursor.set(id, json::parse(*window));
        for (const auto& video :
             state.due_channel_videos(channel.video_scope, std::numeric_limits<double>::max(), INT_MAX)) {
            const auto previous = original_pending.find(video);
            auto job = previous == original_pending.end() ? json::Value::object() : previous->second;
            job.set("channel_id", id);
            if (!job.has("tries")) job.set("tries", 0);
            pending.emplace(video, std::move(job));
        }
        if (channel.recipe.enrichment) {
            const auto cache =
                state.control_get(compat::video::channels, video_channel_cache_scope(*channel.recipe.enrichment) + id);
            if (cache) {
                const auto native = json::parse(*cache);
                const auto& profile = object(native, "profile", true);
                auto cached = json::Value::object();
                cached.set("at", utc_iso(native.find("fetched_at")->as_number()));
                if (const auto* country = profile.find("country")) cached.set("country", *country);
                if (const auto* count = profile.find("subscribers")) cached.set("subscribers", *count);
                channels.set(id, std::move(cached));
            }
        }
        for (const auto& row : state.video_visits(channel.comment_scope))
            visits.insert_or_assign(
                row.video,
                rollback_visit(channel, id, row, object(original_visits, row.video.c_str()), delivered, now));
    }
    video_cursor.set("_versions", as_object(std::move(delivered.video_versions)));
    video_cursor.set("_api_pending", as_object(std::move(pending)));
    video_cursor.set("_channels", std::move(channels));
    comment_cursor.set("schema", format_name(compat::video::comment_schema));
    comment_cursor.set("videos", as_object(std::move(visits)));
    return {writer_state(std::move(video_cursor), state, now, false),
            writer_state(std::move(comment_cursor), state, now, true),
            rollback_quota(recipe, std::move(quota), state, now)};
}

}  // namespace ghn
