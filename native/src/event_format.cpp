#include "event_format.hpp"

#include <algorithm>
#include <cmath>
#include <set>

#include "compat/events.hpp"
#include "pageviews.hpp"
#include "rx.hpp"
#include "spec.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

using strict::Model;
using strict::refuse;

struct Preset {
    std::string_view provider;
    EventFormat format;
    std::string_view language = "en";
};

// Existing counters, handoffs and external event IDs use the original provider.
constexpr Preset presets[] = {
    {compat::events::geo, EventFormat::earthquake_geojson},
    {compat::events::hazards, EventFormat::hazard_feed},
    {compat::events::advisories, EventFormat::hazard_feed, "ja"},
    {compat::events::weather, EventFormat::hazard_feed},
    {compat::events::connectivity, EventFormat::connectivity},
    {compat::events::annotations, EventFormat::annotations},
    {compat::events::views, EventFormat::pageviews},
    {compat::events::edits, EventFormat::edit_events},
    {compat::events::air, EventFormat::aircraft},
    {compat::events::vessels, EventFormat::vessels},
};

struct Format {
    std::string_view name;
    EventFormat format;
};

constexpr Format formats[] = {
    {"hazard_feed", EventFormat::hazard_feed},          {"earthquake_geojson", EventFormat::earthquake_geojson},
    {"connectivity_events", EventFormat::connectivity}, {"outage_annotations", EventFormat::annotations},
    {"pageview_counts", EventFormat::pageviews},        {"edit_events", EventFormat::edit_events},
    {"aircraft_positions", EventFormat::aircraft},      {"vessel_positions", EventFormat::vessels},
};

void read_format(Model& model, FirstAlertRecipe& recipe) {
    recipe.provider = model.str("provider", "", true);
    auto prior = std::ranges::find(presets, recipe.provider, &Preset::provider);
    if (prior != std::end(presets)) {
        if (model.get("format")) refuse(model.where(), "an existing provider binding cannot change format");
        recipe.format = prior->format;
        recipe.language = prior->language;
        recipe.legacy = true;
        if (recipe.format == EventFormat::aircraft) {
            recipe.attribution = compat::events::air_credit;
            recipe.license = "ODbL-1.0";
        } else if (recipe.format == EventFormat::vessels) {
            recipe.attribution = compat::events::vessels_credit;
            recipe.license = "derived-events-only";
        }
        return;
    }
    static const Regex id(R"(\A[a-z][a-z0-9_-]{0,39}\z)");
    if (!id.search(recipe.provider) || recipe.provider == compat::events::view_events)
        refuse(model.where() + ".provider",
               "use a new stable provider ID of up to 40 lowercase letters, digits, _ or -");
    const auto name = model.str("format", "", true);
    auto match = std::ranges::find(formats, name, &Format::name);
    if (match == std::end(formats)) refuse(model.where() + ".format", "unknown event format");
    recipe.format = match->format;
    if (recipe.format == EventFormat::hazard_feed) {
        recipe.language = model.str("language", "en");
        static const Regex language(R"(\A[a-z]{2,3}(?:-[a-zA-Z0-9]{2,8})*\z)");
        if (!language.search(recipe.language) || recipe.language.size() > 35)
            refuse(model.where() + ".language", "use a valid feed language tag");
    }
    if (recipe.format == EventFormat::aircraft || recipe.format == EventFormat::vessels) {
        recipe.attribution = model.str("attribution", "", true);
        recipe.license = model.str("license", "", true);
        if (py_strip(recipe.license).empty() || py_strip(recipe.attribution).empty())
            refuse(model.where(), "provide the original movement feed attribution and license");
    }
}

void read_spikes(Model& params, FirstAlertRecipe::SpikeRule& spikes) {
    spikes.baseline_windows = static_cast<int>(params.integer("baseline_windows", 0, 1, 168));
    spikes.absolute_floor = params.integer("absolute_floor", 0, 1);
    spikes.multiplier = params.flt("multiplier", 1, 1, false);
    spikes.article_url = params.str("article_url", "", true);
    const auto article = replace_all(replace_all(spikes.article_url, "{language}", "en"), "{title}", "Example");
    if (spikes.article_url.find("{language}") == std::string::npos ||
        spikes.article_url.find("{title}") == std::string::npos || url_split(article).scheme != "https" ||
        url_split(article).has_fragment || public_http_host(article).empty())
        refuse(params.where(), "a spike rule needs a public HTTPS article template with language and title");
    const auto* pages = params.get("pages");
    if (!pages || !pages->is_array() || !pages->size() || pages->size() > 500)
        refuse(params.where(), "select between one and 500 exact page titles");
    auto saved = json::Value::array();
    for (const auto& value : pages->as_array()) {
        Model page(value, params.where() + ".pages");
        const auto language = page.literal("language", "", {"zh", "ja", "ko", "tl", "vi", "id", "en"}, true);
        const auto title = replace_all(page.str("title", "", true), "_", " ");
        if (py_strip(title).empty() || py_len(title) > 255) refuse(page.where(), "invalid page title");
        spikes.pages.emplace_back(language, title);
        page.finish();
        saved.push(page.out());
    }
    std::sort(spikes.pages.begin(), spikes.pages.end());
    if (std::adjacent_find(spikes.pages.begin(), spikes.pages.end()) != spikes.pages.end())
        refuse(params.where(), "page pins must be unique");
    params.put("pages", std::move(saved));
}

FirstAlertRecipe::Movement read_movement(Model& params) {
    FirstAlertRecipe::Movement movement;
    movement.watchlist = params.strs("watchlist");
    std::sort(movement.watchlist.begin(), movement.watchlist.end());
    movement.stale_seconds = params.flt("stale_seconds", 0, 0, false, 253402300799.0);
    movement.state_retention_seconds =
        params.flt("state_retention_seconds", 0, movement.stale_seconds, true, 253402300799.0);
    movement.max_entities = static_cast<size_t>(params.integer("max_entities", 0, 1));
    if (!std::isfinite(movement.stale_seconds) || !std::isfinite(movement.state_retention_seconds))
        refuse(params.where(), "movement requires finite freshness and state retention");
    const auto* regions = params.get("regions");
    if (!regions || !regions->is_array() || !regions->size()) refuse(params.where(), "movement requires named regions");
    auto encoded = json::Value::array();
    std::set<std::string> names;
    static const Regex country(R"(\A[A-Z]{2}\z)");
    for (const auto& value : regions->as_array()) {
        Model region(value, params.where() + ".regions");
        const auto name = region.str("name", "", true);
        const auto code = region.str("country", "");
        if (py_strip(name).empty() || !names.insert(name).second || (!code.empty() && !country.search(code)))
            refuse(region.where(), "movement regions require distinct names and optional alpha-2 country codes");
        const auto south = region.flt("south", -91, -90, true, 90);
        const auto north = region.flt("north", -91, south, true, 90);
        const auto west = region.flt("west", -181, -180, true, 180);
        const auto east = region.flt("east", -181, -180, true, 180);
        if (!std::isfinite(south) || !std::isfinite(north) || !std::isfinite(west) || !std::isfinite(east))
            refuse(region.where(), "movement coordinates must be finite");
        movement.regions.push_back({name, code, south, west, north, east});
        region.finish();
        encoded.push(region.out());
    }
    std::sort(movement.regions.begin(), movement.regions.end(),
              [](const auto& left, const auto& right) { return left.name < right.name; });
    params.put("regions", std::move(encoded));
    return movement;
}

}  // namespace

void read_event_feed(strict::Model& m, Site& s, bool v2) {
    const auto& w = m.where();
    using strict::Model;
    using strict::refuse;
    if (const auto* value = m.get("first_alert")) {
        if (!v2) refuse(w, "First Alert requires watch/2");
        Model alert(*value, w + ".first_alert");
        FirstAlertRecipe config;
        read_format(alert, config);
        config.daily_cap = static_cast<int>(alert.integer("daily_cap", 1000, 1, 1'000'000));
        config.max_history = static_cast<int>(alert.integer("max_history", 100000, 1, 1'000'000));
        config.reference_url = alert.str("reference_url", "");
        config.credential_env = alert.str("credential_env", "");
        config.lookback_seconds = static_cast<int>(alert.integer("lookback_seconds", 86400, 1, 86400 * 365));
        config.page_size = static_cast<int>(alert.integer("page_size", 500, 1, 5000));
        config.max_pages = static_cast<int>(alert.integer("max_pages", 10, 1, 200));
        const auto* settings = alert.get("selection");
        const auto empty = json::Value::object();
        Model select(settings ? *settings : empty, alert.where() + ".selection");
        config.watchlist = select.strs("watchlist");
        config.languages = select.strs("languages");
        config.countries = select.strs("countries");
        config.keywords = select.strs("keywords");
        if (const auto* bbox = select.get("bbox")) {
            if (!bbox->is_array() || bbox->as_array().size() != 4)
                refuse(select.where(), "bbox needs four coordinates");
            for (const auto& coordinate : bbox->as_array()) {
                if (!coordinate.is_number() || !std::isfinite(coordinate.as_number()))
                    refuse(select.where(), "bbox needs finite coordinates");
                config.bbox.push_back(coordinate.as_number());
            }
            if (!(config.bbox[0] >= -90 && config.bbox[0] <= config.bbox[2] && config.bbox[2] <= 90 &&
                  config.bbox[1] >= -180 && config.bbox[1] <= config.bbox[3] && config.bbox[3] <= 180))
                refuse(select.where(), "bbox coordinates are out of order or out of range");
            select.put("bbox", *bbox);
        }
        select.finish();
        alert.put("selection", select.out());
        if (!s.cookies.empty() || s.seeds.size() != 1 || s.seeds.front().kind != "first_alert" ||
            url_split(s.seeds.front().url).scheme != "https" || !s.allows(public_http_host(s.seeds.front().url)))
            refuse(alert.where(), "First Alert uses one admitted HTTPS seed without session cookies");
        const auto& url = s.seeds.front().url;
        if (url_split(url).has_fragment) refuse(alert.where(), "First Alert endpoint must not have a fragment");
        if (config.format == EventFormat::connectivity &&
            (url.find("{since}") == std::string::npos || url.find("{until}") == std::string::npos ||
             url_split(config.reference_url).scheme != "https" || public_http_host(config.reference_url).empty()))
            refuse(alert.where(), "connectivity events require a window template and its public reference URL");
        static const Regex env(R"(\A[A-Z_][A-Z0-9_]{0,127}\z)");
        if (config.format == EventFormat::annotations ? !env.search(config.credential_env)
                                                      : !config.credential_env.empty())
            refuse(alert.where(), "only outage annotations require an explicit environment credential binding");
        if (const auto* views = alert.get("pageviews")) {
            if (config.format != EventFormat::pageviews)
                refuse(alert.where(), "pageviews settings require pageview_counts");
            Model params(*views, alert.where() + ".pageviews");
            FirstAlertRecipe::Pageviews pageviews;
            const auto start = params.str("hourly_start", "", true);
            const auto hour = pageview_hour(start);
            const std::string_view directives = "YmdH";
            if (!hour || !std::all_of(directives.begin(), directives.end(), [&](char code) {
                    return url.find(std::string{"%"} + code) != std::string::npos;
                }))
                refuse(params.where(),
                       "pageviews requires an exact UTC hour and a year, month, day and hour URL template");
            pageviews.hourly_start = *hour;
            pageviews.max_uncompressed_bytes = params.integer("max_uncompressed_bytes", 0, 1, 1LL << 36);
            read_spikes(params, pageviews);
            params.finish();
            alert.put("pageviews", params.out());
            config.pageviews = std::move(pageviews);
        } else if (config.format == EventFormat::pageviews)
            refuse(alert.where(), "pageview_counts requires pageviews settings");
        const auto edits_key = config.legacy ? compat::events::edits : "edit_stream";
        if (const auto* edits = alert.get(edits_key)) {
            if (config.format != EventFormat::edit_events)
                refuse(alert.where(), "edit stream settings require edit_events");
            Model params(*edits, alert.where() + "." + edits_key);
            FirstAlertRecipe::EditStream stream;
            read_spikes(params, stream);
            stream.window_seconds = static_cast<int>(params.integer("window_seconds", 0, 1, 86400));
            stream.stream_seconds = static_cast<int>(params.integer("stream_seconds", 0, 1, 86400));
            stream.max_window_events = static_cast<int>(params.integer("max_window_events", 0, 1, 1'000'000));
            const auto windows = stream.stream_seconds / stream.window_seconds;
            if (windows < stream.baseline_windows + 2 || 1LL * windows * stream.max_window_events > 1'000'000)
                refuse(params.where(), "stream must cover baseline and scoring, with at most one million selected "
                                       "events across its windows");
            params.finish();
            alert.put(edits_key, params.out());
            config.edit_stream = std::move(stream);
        } else if (config.format == EventFormat::edit_events)
            refuse(alert.where(), "edit_events requires stream settings");
        const bool movement_provider = config.format == EventFormat::aircraft || config.format == EventFormat::vessels;
        if (const auto* movement = alert.get("movement")) {
            if (!movement_provider || url_split(config.reference_url).scheme != "https" ||
                public_http_host(config.reference_url).empty() || url_split(config.reference_url).has_fragment)
                refuse(alert.where(), "movement routes require a public HTTPS attribution URL and movement settings");
            Model params(*movement, alert.where() + ".movement");
            config.movement = read_movement(params);
            params.finish();
            alert.put("movement", params.out());
        } else if (movement_provider)
            refuse(alert.where(), "movement providers require movement settings");
        const auto maritime_key = config.legacy ? compat::events::vessels : "vessel_stream";
        if (const auto* maritime = alert.get(maritime_key)) {
            if (config.format != EventFormat::vessels)
                refuse(alert.where(), "stream settings require vessel_positions");
            Model params(*maritime, alert.where() + "." + maritime_key);
            FirstAlertRecipe::Maritime stream;
            stream.stream_seconds = static_cast<int>(params.integer("stream_seconds", 0, 1, 3600));
            stream.max_reports = static_cast<int>(params.integer("max_reports", 0, 1, 100000));
            static const Regex mmsi(R"(\A[0-9]{9}\z)");
            const auto& ids = config.movement->watchlist;
            if (ids.size() > 200 ||
                std::any_of(ids.begin(), ids.end(), [&](const auto& id) { return !mmsi.search(id); }))
                refuse(params.where(), "a vessel stream accepts at most 200 nine-digit watchlist entries");
            params.finish();
            alert.put(maritime_key, params.out());
            config.maritime = stream;
        } else if (config.format == EventFormat::vessels)
            refuse(alert.where(), "vessel_positions requires stream settings");
        alert.finish();
        m.put("first_alert", alert.out());
        s.first_alert = std::move(config);
    }
}
}  // namespace ghn
