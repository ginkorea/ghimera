#include "registry.hpp"
#include "spec.hpp"
#include "record_contract.hpp"
#include "artifact_policy.hpp"

#include <algorithm>

#define TOML_EXCEPTIONS 1
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <sstream>

#include "../third_party/tomlplusplus/toml.hpp"
#include "bluesky.hpp"
#include "forum.hpp"
#include "html.hpp"
#include "pageviews.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "strict.hpp"
#include "tor.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

using strict::Model;
using strict::refuse;

namespace {

json::Value node_to_json(const toml::node& n) {
    if (auto t = n.as_table()) {
        json::Value out = json::Value::object();
        for (auto&& [k, v] : *t) out.members().emplace_back(std::string(k.str()), node_to_json(v));
        return out;
    }
    if (auto a = n.as_array()) {
        json::Value out = json::Value::array();
        for (auto&& v : *a) out.push(node_to_json(v));
        return out;
    }
    if (auto s = n.as_string()) return json::Value(s->get());
    if (auto i = n.as_integer()) return json::Value(static_cast<long long>(i->get()));
    if (auto f = n.as_floating_point()) return json::Value(f->get());
    if (auto b = n.as_boolean()) return json::Value(b->get());
    if (n.is_date()) {
        std::ostringstream day;
        day << n.as_date()->get();
        return json::Value(day.str());
    }
    return json::Value("");  // times: no spec field takes one; the field check refuses it
}

const Regex& id_pattern() {
    static const Regex re("\\A[A-Za-z0-9][A-Za-z0-9._-]*\\Z");
    return re;
}

void check_patterns(const std::vector<std::string>& values, const std::string& where) {
    for (const auto& p : values) {
        try {
            check_pattern(p);
        } catch (const std::invalid_argument& e) {
            refuse(where, "pattern '" + p + "' " + e.what());
        }
    }
}

void check_selectors(const std::vector<std::string>& values, const std::string& where) {
    for (const auto& s : values) {
        std::string error = check_selector(s);
        if (!error.empty()) refuse(where, "selector '" + s + "': " + error);
    }
}

void check_zone(const std::string& zone, const std::string& where) {
    if (!zone_known(zone)) refuse(where, "unknown time zone '" + zone + "'");
}

void check_template(const std::string& value, const std::string& where, bool dotted) {
    // {name} placeholders over top-level fields; {{ and }} are literal braces.
    static const Regex name("\\A[^\\W\\d]\\w*\\Z");
    static const Regex path("\\A[^\\W\\d]\\w*(?:[.][^\\W\\d]\\w*)*\\Z");
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '{') {
            if (i + 1 < value.size() && value[i + 1] == '{') { ++i; continue; }
            size_t close = value.find('}', i);
            if (close == std::string::npos) refuse(where, "template '" + value + "': unmatched '{'");
            std::string field = value.substr(i + 1, close - i - 1);
            if (!(dotted ? path : name).search(field)) refuse(where, "template has an invalid field name");
            i = close;
        } else if (c == '}') {
            if (i + 1 < value.size() && value[i + 1] == '}') { ++i; continue; }
            refuse(where, "template '" + value + "': single '}'");
        }
    }
}

RecordsMapping read_records(const json::Value& raw, const std::string& where, json::Value& out, bool api_rows) {
    Model m(raw, where);
    RecordsMapping r;
    r.api_rows = api_rows;
    r.path = m.str("path", "");
    r.id = m.str("id", "", true);
    r.title = m.str("title", "", true);
    r.body = m.str("body", "");
    r.url = m.str("url", "");
    r.event_start = m.str("event_start", "");
    r.event_end = m.str("event_end", "");
    r.published = m.str("published", "");
    r.organiser = m.str("organiser", "");
    r.date_zone = m.str("date_zone", "");
    if (py_len(r.id) < 1) refuse(where + ".id", "is not empty");
    if (py_len(r.title) < 1) refuse(where + ".title", "is not empty");
    if (const json::Value* f = m.get("format")) {
        if (!f->is_string() || (f->as_string() != "json" && f->as_string() != "csv"))
            refuse(where + ".format", "is json or csv");
        r.format = f->as_string();
        m.put("format", r.format);
    }
    if (m.get("require")) {
        r.require = m.strs("require");
        r.has_require = true;
    }
    if (!api_rows && m.get("links_path")) {
        r.links_path = m.str("links_path", "");
        static const Regex path(R"(\A[^\W\d]\w*(?:[.][^\W\d]\w*)*\Z)");
        if (!path.search(r.links_path) || r.format == "csv")
            refuse(where + ".links_path", "needs a dotted path to a JSON array of URLs");
    }
    if (api_rows) {
        r.author_id = m.str("author_id", "");
        r.author_name = m.str("author_name", "");
        r.author_scope = m.str("author_scope", "");
        r.post_id = m.str("post_id", "");
        r.parent_id = m.str("parent_id", "");
        if (m.get("parent_record_key")) r.parent_record_key = m.str("parent_record_key", "");
        r.root_id = m.str("root_id", "");
        r.post_kind = m.literal("post_kind", "", {"", "post", "reply", "repost", "quote", "comment", "story", "video", "thread_start"});
        r.links_path = m.str("links_path", "");
        if (m.get("withdrawal_field")) {
            r.withdrawal_field = m.str("withdrawal_field", "", true);
            static const Regex field(R"(\A[^\W\d]\w*(?:\.[^\W\d]\w*)*\z)");
            if (!field.search(r.withdrawal_field) || r.url.empty() || r.published.empty())
                refuse(where + ".withdrawal_field", "requires a dotted boolean field, a URL and a publication date");
        }
        if (r.author_id.empty() != r.author_scope.empty())
            refuse(where, "an API author_id requires author_scope");
        if (r.post_id.empty() && (!r.parent_id.empty() || !r.root_id.empty() || !r.post_kind.empty()))
            refuse(where, "API conversation fields require post_id");
        if (r.parent_id.empty() && !r.parent_record_key.empty())
            refuse(where, "parent_record_key requires parent_id");
        for (const auto* pattern : {&r.author_id, &r.author_name, &r.post_id, &r.parent_id, &r.parent_record_key, &r.root_id})
            check_template(*pattern, where, true);
    }
    for (const auto& [field, value] : std::vector<std::pair<std::string, std::string>>{
             {"id", r.id}, {"title", r.title}, {"body", r.body}, {"url", r.url}})
        check_template(value, where + "." + field, api_rows);
    static const Regex part("\\A[^\\W\\d]\\w*\\Z");
    if (!r.path.empty())
        for (std::string seg : split(r.path, '.')) {
            if (ends_with(seg, "[]")) seg = seg.substr(0, seg.size() - 2);
            if (!part.search(seg)) refuse(where + ".path", "is not dotted field names");
        }
    if (r.event_start.empty() && r.published.empty())
        refuse(where, "a records mapping names event_start, published, or both");
    if (r.format == "csv" && !r.path.empty()) refuse(where, "a CSV document is the list; it has no records path");
    if (!r.date_zone.empty()) check_zone(r.date_zone, where + ".date_zone");
    m.finish();
    out = m.out();
    return r;
}

ApiRecipe read_api(const json::Value& raw, const std::string& where, const std::string& url, json::Value& out, bool mapped = false) {
    Model m(raw, where);
    ApiRecipe a;
    a.cursor_path = m.str("cursor_path", "");
    a.cursor_parameter = m.str("cursor_parameter", "");
    a.cursor_error_path = m.str("cursor_error_path", "");
    a.cursor_errors = m.strs("cursor_errors");
    a.credential_env = m.str("credential_env", "");
    a.credential_header = m.str("credential_header", "");
    a.credential_prefix = m.str("credential_prefix", "");
    a.quota_scope = m.str("quota_scope", "");
    a.quota_timezone = m.str("quota_timezone", "UTC");
    a.daily_units = static_cast<int>(m.integer("daily_units", 0, 0, 1000000000));
    a.request_units = static_cast<int>(m.integer("request_units", 1, 1, 1000000));
    a.reserve_units = static_cast<int>(m.integer("reserve_units", 0, 0, 1000000000));
    a.quota_error_path = m.str("quota_error_path", "");
    a.quota_errors = m.strs("quota_errors");
    static const Regex name("\\A[A-Za-z_][A-Za-z0-9_]{0,95}\\z");
    static const Regex header("\\A(?:authorization|x-[a-z0-9-]{1,60})\\z");
    static const Regex path("\\A[A-Za-z_][A-Za-z0-9_]*(?:[.][A-Za-z_][A-Za-z0-9_]*)*\\z");
    static const Regex list_path("\\A[A-Za-z_][A-Za-z0-9_]*(?:\\[\\])?(?:[.][A-Za-z_][A-Za-z0-9_]*(?:\\[\\])?)*\\z");
    if (mapped) {
        if (m.get("pagination")) {
            a.pagination = m.literal("pagination", "cursor", {"cursor", "page", "offset", "next"});
            if (a.cursor_path.empty()) refuse(where + ".pagination", "requires cursor_path and cursor_parameter");
        }
        if (m.get("max_stale_pages"))
            a.max_stale_pages = static_cast<int>(m.integer("max_stale_pages", 2, 1, 100));
        if (m.get("children_path")) {
            a.children_path = m.str("children_path", "", true);
            if (!path.search(a.children_path)) refuse(where + ".children_path", "expected a dotted array path");
            a.max_children = static_cast<int>(m.integer("max_children", 1000, 1, 10000));
        }
        if (m.get("public_cursor")) {
            a.public_cursor = m.boolean("public_cursor", false);
            if (a.public_cursor && (a.cursor_path.empty() || !a.credential_env.empty() || !a.quota_scope.empty()))
                refuse(where + ".public_cursor", "requires an uncredentialed, unmetered paginated endpoint");
        }
    }
    const auto endpoint = url_split(url);
    if (url.size() > 4096 || public_http_host(url).empty() || endpoint.has_fragment || endpoint.scheme != "https")
        refuse(where, "API seeds require a credential-free HTTPS URL");
    if (a.cursor_path.empty() != a.cursor_parameter.empty() ||
        (!a.cursor_path.empty() && (!path.search(a.cursor_path) || !name.search(a.cursor_parameter))))
        refuse(where, "cursor_path and cursor_parameter are a pair of field names");
    if (a.cursor_error_path.empty() != a.cursor_errors.empty() ||
        (!a.cursor_error_path.empty() && (a.cursor_path.empty() || !list_path.search(a.cursor_error_path))))
        refuse(where, "cursor errors require a configured cursor and a complete error mapping");
    for (const auto& param : split(endpoint.query, '&'))
        if (!a.cursor_parameter.empty() && param.substr(0, param.find('=')) == a.cursor_parameter)
            refuse(where, "omit the cursor parameter from the seed URL");
    if (a.credential_env.empty() != a.credential_header.empty() ||
        (!a.credential_env.empty() && (!name.search(a.credential_env) || !header.search(ascii_lower(a.credential_header)))) ||
        (!a.credential_prefix.empty() && (a.credential_prefix != "Bearer " ||
                                           ascii_lower(a.credential_header) != "authorization")))
        refuse(where, "credentials require an environment name and an Authorization or X- header");
    if (a.quota_scope.empty() != (a.daily_units == 0) || (!a.quota_scope.empty() &&
        (!id_pattern().search(a.quota_scope) || a.quota_scope.size() > 96 ||
         static_cast<long long>(a.request_units) + a.reserve_units > a.daily_units)) ||
        (a.quota_scope.empty() && a.reserve_units) || (a.quota_error_path.empty() != a.quota_errors.empty()) ||
        (!a.quota_error_path.empty() && (a.quota_scope.empty() || !list_path.search(a.quota_error_path))))
        refuse(where, "quota requires a scope, units, and a complete error mapping when configured");
    check_zone(a.quota_timezone, where + ".quota_timezone");
    m.finish();
    out = m.out();
    return a;
}

void check_youtube_endpoint(const std::string& endpoint, const std::string& where) {
    const auto url = url_split(endpoint);
    if (endpoint.size() > 4096 || url.scheme != "https" || url.has_query || url.has_fragment || public_http_host(endpoint).empty())
        refuse(where, "YouTube API endpoints must be credential-free HTTPS URLs without query parameters");
}

YoutubeAtomRecipe::VideoRecipe read_youtube_enrichment(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    YoutubeAtomRecipe::VideoRecipe recipe;
    recipe.videos_url = m.str("videos_url", "", true);
    recipe.channels_url = m.str("channels_url", "", true);
    recipe.terms_decision = m.str("terms_decision", "");
    check_youtube_endpoint(recipe.videos_url, where + ".videos_url");
    check_youtube_endpoint(recipe.channels_url, where + ".channels_url");
    recipe.channel_cache_seconds = m.integer("channel_cache_seconds", 86400, 60, 30 * 86400);
    recipe.batches_per_run = m.integer("batches_per_run", 4, 1, 100);
    const auto* api = m.get("api");
    if (!api) refuse(where, "video enrichment requires API settings");
    json::Value api_out;
    recipe.api = read_api(*api, where + ".api", recipe.videos_url, api_out);
    if (recipe.api.quota_scope.empty() || recipe.api.credential_env.empty() || !recipe.api.cursor_path.empty())
        refuse(where, "video enrichment requires a quota and header credential and uses ID batches");
    m.put("api", std::move(api_out));
    m.finish();
    out = m.out();
    return recipe;
}

YoutubeCommentsRecipe read_youtube_comments(const json::Value& raw, const std::string& where, json::Value& out) {
    Model m(raw, where);
    YoutubeCommentsRecipe recipe;
    recipe.threads_url = m.str("threads_url", "", true);
    recipe.replies_url = m.str("replies_url", "", true);
    recipe.terms_decision = m.str("terms_decision", "");
    check_youtube_endpoint(recipe.threads_url, where + ".threads_url");
    check_youtube_endpoint(recipe.replies_url, where + ".replies_url");
    recipe.offsets_seconds = m.ints("offsets_seconds", {3600, 21600, 86400});
    if (const auto* offsets = raw.find("offsets_seconds"))
        for (const auto& value : offsets->as_array())
            if (value.as_int() < 0 || value.as_int() > 30 * 86400)
                refuse(where, "comment offset is outside the supported range");
    if (recipe.offsets_seconds.empty() || recipe.offsets_seconds.size() > 32 ||
        !std::is_sorted(recipe.offsets_seconds.begin(), recipe.offsets_seconds.end()) ||
        recipe.offsets_seconds.front() < 0 || recipe.offsets_seconds.back() > 30 * 86400)
        refuse(where, "comment offsets must be ordered and within 30 days");
    if (m.get("priority")) recipe.priority = m.boolean("priority", false);
    recipe.pages_per_visit = m.integer("pages_per_visit", recipe.priority ? 20 : 5, 1, 100);
    recipe.reply_pages_per_visit = m.integer("reply_pages_per_visit", recipe.priority ? 20 : 5, 0, 100);
    recipe.videos_per_run = m.integer("videos_per_run", 10, 1, 500);
    recipe.backfill_seconds = m.integer("backfill_seconds", 172800, 0, 30 * 86400);
    recipe.items_per_run = m.integer("items_per_run", 500, 1, 10000);
    const auto* api = m.get("api");
    if (!api) refuse(where, "comment collection requires API settings");
    json::Value api_out;
    recipe.api = read_api(*api, where + ".api", recipe.threads_url, api_out);
    if (recipe.api.quota_scope.empty() || recipe.api.credential_env.empty() ||
        recipe.api.cursor_path != "nextPageToken" || recipe.api.cursor_parameter != "pageToken")
        refuse(where, "comments need a quota, header credential and YouTube page token mapping");
    m.put("api", std::move(api_out));
    m.finish();
    out = m.out();
    return recipe;
}

void check_host_list(const std::vector<std::string>& hosts, const std::string& where) {
    static const Regex host("\\A\\.?[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)*\\.[a-z0-9-]*[a-z][a-z0-9-]*\\Z");
    for (const auto& h : hosts) if (!host.search(h)) refuse(where, "'" + h + "' is not a lower-case host name (or .domain)");
}

void read_open_web(Model& m, Seed& s) {
    if (m.get("language")) {
        s.language = m.str("language", "");
        if (!Regex(R"(\A[A-Za-z]{2,3}(?:-[A-Za-z0-9]{2,8})*\z)").search(s.language)) refuse(m.where() + ".language", "is a language tag, like ja or zh-TW");
    }
    const bool open = m.get("open_web") && m.boolean("open_web", false);
    ElsewhereRule rule;
    for (const auto& [key, hosts] : {std::pair{"allow_hosts", &rule.allow}, std::pair{"deny_hosts", &rule.deny}})
        if (m.get(key)) check_host_list(*hosts = m.strs(key), m.where() + "." + key);
    if (m.get("max_new_hosts")) rule.max_new_hosts = static_cast<int>(m.integer("max_new_hosts", 5, 1, 100));
    if (open) s.elsewhere = std::move(rule);
    else if (m.get("allow_hosts") || m.get("deny_hosts") || m.get("max_new_hosts"))
        refuse(m.where(), "allow_hosts, deny_hosts and max_new_hosts need open_web = true");
}
#include "spec_fetch.inc"

Seed read_seed(const json::Value& raw, const std::string& where, json::Value& out, bool v2) {
    Model m(raw, where);
    Seed s;
    s.url = m.str("url", "", true);
    s.kind = m.literal("kind", "list", seed_kinds());
    if (s.kind == "search") {
        if (!v2) refuse(where + ".kind", "search seeds require ghimera.watch/2");
        s.query = m.str("query", "", true);
        if (const auto length = py_len(s.query); length < 3 || length > 300) refuse(where + ".query", "is 3 to 300 characters");
        s.results = static_cast<int>(m.integer("results", 10, 1, 20));
        s.every_seconds = static_cast<int>(m.integer("every_seconds", 21600, 600, 604800));
        read_open_web(m, s);
    }
    if (s.kind == "naver_search") s.naver_query = m.str("naver_query", "", true);
    s.index_pointer_pattern = m.str("index_pointer_pattern", "");
    s.index_delimiter = m.str("index_delimiter", "\t");
    s.index_url_column = static_cast<int>(m.integer("index_url_column", 4, 0));
    s.index_window_minutes = static_cast<int>(m.integer("index_window_minutes", 0, 0, 1440));
    s.index_backfill_windows = static_cast<int>(m.integer("index_backfill_windows", 0, 0, 20000));
    s.index_files_per_run = static_cast<int>(m.integer("index_files_per_run", 4, 1, 200));
    static const Regex http("\\Ahttps?://[^/\\s]+");
    if (!http.search(s.url)) refuse(where + ".url", "seed '" + s.url + "' is not an absolute http(s) URL");
    if (const auto* raw_artifact = m.get("artifact")) {
        if (!v2 || s.kind != "artifact") refuse(where, "artifact settings require an artifact seed in ghimera.watch/2");
        s.artifact = artifacts::validate(*raw_artifact, s.url, where + ".artifact");
        m.put("artifact", s.artifact);
    } else if (s.kind == "artifact") refuse(where, "supply artifact format and original storage approval");
    if (const json::Value* r = m.get("records")) {
        json::Value rec_out;
        s.records = read_records(*r, where + ".records", rec_out, s.kind == "api");
        m.put("records", rec_out);
    }
    if (const auto* r = m.get("ranked_chart")) {
        if (!v2 || s.kind != "ranked_html")
            refuse(where + ".ranked_chart", "requires a ghimera.watch/2 ranked_html seed");
        Model chart(*r, where + ".ranked_chart");
        RankedChartMapping mapping;
        mapping.kind = chart.literal("kind", "board", {"board", "aggregate"});
        mapping.name = py_strip(chart.str("name", "", true));
        if (mapping.name.empty()) refuse(chart.where() + ".name", "names the chart");
        mapping.rows = chart.str("rows", "", true);
        mapping.rank = chart.str("rank", "", true);
        mapping.headline = chart.str("headline", "", true);
        mapping.platform = chart.str("platform", "");
        mapping.heat = chart.str("heat", "");
        mapping.date = chart.str("date", "");
        mapping.min_rows = static_cast<int>(chart.integer("min_rows", 1, 1, 500));
        for (const auto* required : {&mapping.rows, &mapping.rank, &mapping.headline})
            if (required->empty()) refuse(chart.where(), "requires row, rank and headline selectors");
        for (const auto* selector : {&mapping.rows, &mapping.rank, &mapping.headline,
                                     &mapping.platform, &mapping.heat, &mapping.date})
            if (!selector->empty()) check_selectors({*selector}, chart.where());
        chart.finish();
        m.put("ranked_chart", chart.out());
        s.ranked_chart = std::move(mapping);
    }
    if (s.kind == "ranked_html" && !s.ranked_chart)
        refuse(where, "ranked_html seeds require a ranked_chart mapping");
    if (s.kind == "index") {
        if (s.index_pointer_pattern.empty()) refuse(where, "an index seed names index_pointer_pattern");
        if (s.index_delimiter.empty()) refuse(where, "an index seed names a nonempty index_delimiter");
        check_patterns({s.index_pointer_pattern}, where + ".index_pointer_pattern");
    }
    if (const auto* a = m.get("api")) {
        if (!v2 || s.kind != "api") refuse(where + ".api", "requires a ghimera.watch/2 API seed");
        json::Value api_out;
        s.api = read_api(*a, where + ".api", s.url, api_out, true);
        m.put("api", std::move(api_out));
    }
    if ((s.kind == "records" || s.kind == "api") != s.records.has_value())
        refuse(where, "records and API seeds require a records mapping");
    if (s.kind == "api" && (!s.api || s.records->format == "csv"))
        refuse(where, "API seeds require API settings and a JSON records mapping");
    if (const auto* recipe = m.get("youtube_atom")) {
        if (!v2 || s.kind != "youtube_atom")
            refuse(where + ".youtube_atom", "requires a ghimera.watch/2 youtube_atom seed");
        Model atom(*recipe, where + ".youtube_atom");
        YoutubeAtomRecipe youtube{atom.str("channel_id", "", true), atom.str("canonical_origin", "", true), {}, {}};
        static const Regex channel("\\A[A-Za-z0-9_-]{1,128}\\z");
        if (!channel.search(youtube.channel_id)) refuse(where, "invalid YouTube channel ID");
        const auto endpoint = url_split(s.url);
        const auto origin = url_split(youtube.canonical_origin);
        if (endpoint.scheme != "https" || public_http_host(s.url).empty() || endpoint.has_fragment ||
            origin.scheme != "https" || public_http_host(youtube.canonical_origin).empty() ||
            (!origin.path.empty() && origin.path != "/") || origin.has_query || origin.has_fragment)
            refuse(where, "YouTube Atom requires an HTTPS feed URL and canonical origin");
        if (const auto* comments = atom.get("comments")) {
            json::Value comment_out;
            youtube.comments = read_youtube_comments(*comments, atom.where() + ".comments", comment_out);
            atom.put("comments", std::move(comment_out));
        }
        if (const auto* enrichment = atom.get("enrichment")) {
            json::Value enrichment_out;
            youtube.enrichment = read_youtube_enrichment(*enrichment, atom.where() + ".enrichment", enrichment_out);
            atom.put("enrichment", std::move(enrichment_out));
        }
        atom.finish();
        m.put("youtube_atom", atom.out());
        s.youtube_atom = std::move(youtube);
    }
    if (s.kind == "youtube_atom" && !s.youtube_atom) refuse(where, "missing YouTube Atom settings");
    if (const auto* raw_stream = m.get("jetstream")) {
        if (!v2 || s.kind != "jetstream") refuse(where, "Jetstream requires a ghimera.watch/2 jetstream seed");
        Model stream(*raw_stream, where + ".jetstream");
        JetstreamRecipe recipe;
        recipe.profile_url = stream.str("profile_url", "", true);
        recipe.profile_terms_decision = stream.str("profile_terms_decision", "", true);
        recipe.canonical_origin = stream.str("canonical_origin", "", true);
        recipe.actors = stream.strs("actors");
        recipe.languages = stream.strs("languages");
        recipe.body_patterns = stream.strs("body_patterns");
        recipe.keywords = stream.strs("keywords", false);
        std::erase(recipe.keywords, "");
        for (auto& keyword : recipe.keywords) keyword = utf8_casefold(keyword);
        if (stream.get("require_reported_place"))
            recipe.require_reported_place = stream.boolean("require_reported_place", false);
        recipe.allow_unfiltered = stream.boolean("allow_unfiltered", false);
        recipe.lookback_seconds = stream.integer("lookback_seconds", 300, 0, 86400);
        recipe.events_per_run = stream.integer("events_per_run", 1000, 1, 10000);
        recipe.duration_seconds = stream.integer("duration_seconds", 20, 1, 300);
        recipe.idle_seconds = stream.integer("idle_seconds", 5, 1, recipe.duration_seconds);
        if (stream.get("daily_cap")) recipe.daily_cap = stream.integer("daily_cap", 10000, 1, 1000000000);
        for (const auto* endpoint : {&s.url, &recipe.profile_url, &recipe.canonical_origin}) {
            const auto parsed = url_split(*endpoint);
            if (parsed.scheme != "https" || public_http_host(*endpoint).empty() || parsed.has_query ||
                parsed.has_fragment || std::any_of(endpoint->begin(), endpoint->end(), [](unsigned char ch) { return ch <= 32 || ch == 127; }))
                refuse(stream.where(), "requires HTTPS URLs without credentials, queries or fragments");
            if (endpoint == &recipe.canonical_origin && !parsed.path.empty() && parsed.path != "/")
                refuse(stream.where(), "the canonical URL must be an origin");
        }
        if (recipe.actors.empty() && recipe.languages.empty() && recipe.body_patterns.empty() &&
            recipe.keywords.empty() && !recipe.require_reported_place && !recipe.allow_unfiltered)
            refuse(stream.where(), "set a selector or explicitly allow an unfiltered post subscription");
        if (recipe.actors.size() > 200 || recipe.languages.size() > 100 ||
            recipe.body_patterns.size() > 100 || recipe.keywords.size() > 100)
            refuse(stream.where(), "too many selectors for one shard");
        for (auto& actor : recipe.actors) {
            actor = py_strip(actor);
            actor.erase(0, actor.find_first_not_of('@'));
            if (!bluesky_actor(actor)) refuse(stream.where(), "invalid actor handle or DID");
            if (!bluesky_did(actor)) actor = ascii_lower(actor);
        }
        static const Regex language("\\A[A-Za-z]{2,8}(?:-[A-Za-z0-9]{1,8})*\\z");
        for (auto& lang : recipe.languages) {
            if (!language.search(lang)) refuse(stream.where(), "invalid language tag");
            lang = ascii_lower(lang.substr(0, lang.find('-')));
        }
        check_patterns(recipe.body_patterns, stream.where() + ".body_patterns");
        if (recipe.profile_terms_decision.empty()) refuse(stream.where(), "profile terms decision is empty");
        stream.finish();
        m.put("jetstream", stream.out());
        s.jetstream = std::move(recipe);
    }
    if (s.kind == "jetstream" && !s.jetstream) refuse(where, "missing Jetstream settings");
    if (const auto* raw_telegram = m.get("telegram")) {
        if (!v2 || s.kind != "telegram") refuse(where, "Telegram requires a ghimera.watch/2 telegram seed");
        Model telegram(*raw_telegram, where + ".telegram");
        TelegramRecipe recipe;
        recipe.binding = telegram.str("binding", "", true);
        recipe.canonical_origin = telegram.str("canonical_origin", "", true);
        recipe.channels = telegram.strs("channels");
        recipe.duration_seconds = telegram.integer("duration_seconds", 120, 2, 600);
        recipe.rpc_per_run = telegram.integer("rpc_per_run", 200, 1, 10000);
        recipe.audio = telegram.boolean("audio", false);
        if (!id_pattern().search(recipe.binding)) refuse(telegram.where(), "invalid private binding name");
        const auto endpoint = url_split(s.url);
        const auto origin = url_split(recipe.canonical_origin);
        if (endpoint.scheme != "https" || public_http_host(s.url).empty() || endpoint.has_query || endpoint.has_fragment ||
            (!endpoint.path.empty() && endpoint.path != "/") ||
            origin.scheme != "https" || public_http_host(recipe.canonical_origin).empty() ||
            origin.has_query || origin.has_fragment || (!origin.path.empty() && origin.path != "/"))
            refuse(telegram.where(), "requires a public HTTPS policy origin and a public HTTPS post origin");
        if (recipe.channels.empty() || recipe.channels.size() > 500)
            refuse(telegram.where(), "configure between 1 and 500 public channels");
        static const Regex username("\\A[a-zA-Z][a-zA-Z0-9_]{0,31}\\z");
        std::set<std::string> channels;
        for (auto& name : recipe.channels) {
            name = ascii_lower(name);
            if (!username.search(name) || !channels.insert(name).second)
                refuse(telegram.where(), "invalid or repeated public channel username");
        }
        telegram.finish();
        m.put("telegram", telegram.out());
        s.telegram = std::move(recipe);
    }
    if (s.kind == "telegram" && !s.telegram) refuse(where, "missing Telegram settings");
    read_listing(raw, m, s, where, v2);
    m.finish();
    out = m.out();
    return s;
}

void read_wikimedia_spikes(Model& params, FirstAlertRecipe::WikimediaSpikes& spikes) {
    spikes.baseline_windows = static_cast<int>(params.integer("baseline_windows", 0, 1, 168));
    spikes.absolute_floor = params.integer("absolute_floor", 0, 1);
    spikes.multiplier = params.flt("multiplier", 1, 1, false);
    spikes.article_url = params.str("article_url", "", true);
    const auto article = replace_all(replace_all(spikes.article_url, "{language}", "en"), "{title}", "Example");
    if (spikes.article_url.find("{language}") == std::string::npos || spikes.article_url.find("{title}") == std::string::npos ||
        url_split(article).scheme != "https" || url_split(article).has_fragment || public_http_host(article).empty())
        refuse(params.where(), "Wikimedia needs a public HTTPS article template with language and title");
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
        refuse(params.where(), "Wikimedia page pins must be unique");
    params.put("pages", std::move(saved));
}

FirstAlertRecipe::Movement read_movement(Model& params) {
    FirstAlertRecipe::Movement movement;
    movement.watchlist = params.strs("watchlist");
    std::sort(movement.watchlist.begin(), movement.watchlist.end());
    movement.stale_seconds = params.flt("stale_seconds", 0, 0, false, 253402300799.0);
    movement.state_retention_seconds = params.flt("state_retention_seconds", 0, movement.stale_seconds, true, 253402300799.0);
    movement.max_entities = static_cast<size_t>(params.integer("max_entities", 0, 1));
    if (!std::isfinite(movement.stale_seconds) || !std::isfinite(movement.state_retention_seconds))
        refuse(params.where(), "movement requires finite freshness and state retention");
    const auto* regions = params.get("regions");
    if (!regions || !regions->is_array() || !regions->size())
        refuse(params.where(), "movement requires named regions");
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
    std::sort(movement.regions.begin(), movement.regions.end(), [](const auto& left, const auto& right) { return left.name < right.name; });
    params.put("regions", std::move(encoded));
    return movement;
}

void read_html_messages(Model& model, HtmlMessages& mapping) {
    mapping.row = model.str("row", "", true);
    mapping.id_selector = model.str("id_selector", "");
    mapping.id_attribute = model.str("id_attribute", "", true);
    mapping.id_pattern = model.str("id_pattern", "");
    mapping.body = model.str("body", "", true);
    mapping.permalink = model.str("permalink", "");
    mapping.published = model.str("published", "");
}

void validate_html_messages(const HtmlMessages& mapping, const std::string& where) {
    static const Regex attribute(R"(\A[A-Za-z_][A-Za-z0-9_.-]*\z)");
    if (!attribute.search(mapping.id_attribute) || mapping.row.empty() || mapping.body.empty())
        refuse(where, "requires a stable ID attribute and nonempty row and body selectors");
    if (mapping.reply.empty() != mapping.reply_id_attribute.empty() ||
        (!mapping.reply.empty() && !attribute.search(mapping.reply_id_attribute)))
        refuse(where, "a reply selector requires a paired reply ID attribute");
    if ((!mapping.parent_attribute.empty() && !attribute.search(mapping.parent_attribute)) ||
        (!mapping.author_id_attribute.empty() && (mapping.author.empty() || !attribute.search(mapping.author_id_attribute))))
        refuse(where, "requires valid attribute names and a selector for the author ID");
    for (const auto* selector : {&mapping.row, &mapping.id_selector, &mapping.body, &mapping.permalink,
                                 &mapping.published, &mapping.next, &mapping.reply, &mapping.author}) {
        if (selector->empty()) continue;
        if (starts_with(*selector, "xpath:")) refuse(where, "requires CSS selectors");
        check_selectors({*selector}, where);
    }
    if (!mapping.id_pattern.empty()) {
        check_patterns({mapping.id_pattern}, where + ".id_pattern");
        if (!Regex(mapping.id_pattern).has_group("id")) refuse(where + ".id_pattern", "requires a named id capture");
    }
}

PublisherCommentJson read_publisher_comment_json(Model& model, bool shared_layout) {
    PublisherCommentJson mapping;
    mapping.rows = model.str("rows", "");
    mapping.id = model.str("id", "", true);
    mapping.body = model.str("body", "", true);
    mapping.parent = model.str("parent", "");
    mapping.author_id = model.str("author_id", "");
    mapping.author_name = model.str("author_name", "");
    mapping.published = model.str("published", "");
    mapping.permalink = model.str("permalink", "");
    mapping.links = model.str("links", "");
    mapping.inline_replies = model.str("inline_replies", "");
    mapping.next = model.str("next", "");
    mapping.cursor_parameter = model.str("cursor_parameter", "");
    if (!shared_layout) {
        mapping.host = model.str("host", "");
        mapping.terms_decision = model.str("terms_decision", "");
    }
    mapping.format = model.literal("format", "json", {"json", "jsonp"});
    mapping.body_format = model.literal("body_format", "text", {"text", "html"});
    static const Regex path(R"(\A[^.\s\[\]]+(?:\.[^.\s\[\]]+)*\z)");
    for (const auto* field : {&mapping.rows, &mapping.id, &mapping.body, &mapping.parent, &mapping.author_id,
                              &mapping.author_name, &mapping.published, &mapping.permalink, &mapping.links,
                              &mapping.inline_replies, &mapping.next})
        if (!field->empty() && !path.search(*field)) refuse(model.where(), "requires dotted JSON field paths");
    if (mapping.id.empty() || mapping.body.empty()) refuse(model.where(), "requires comment ID and body paths");
    static const Regex parameter(R"(\A[A-Za-z_][A-Za-z0-9_-]{0,95}\z)");
    if (!mapping.cursor_parameter.empty() && (mapping.next.empty() || !parameter.search(mapping.cursor_parameter)))
        refuse(model.where(), "a cursor parameter requires a next field and a valid query parameter name");
    if (!mapping.host.empty() && public_http_host("https://" + mapping.host) != mapping.host)
        refuse(model.where(), "the JSON host must be an exact HTTPS host name");
    model.finish();
    return mapping;
}

bool read_publisher_comment_layout(Model& model, PublisherComments& mapping, bool shared_layout = false) {
    if (const auto* raw_json = model.get("json")) {
        Model fields(*raw_json, model.where() + ".json");
        mapping.json = read_publisher_comment_json(fields, shared_layout);
        model.put("json", fields.out());
    }
    const bool inline_html = model.get("row") || !mapping.json;
    if (inline_html) {
        read_html_messages(model, mapping);
        mapping.parent_attribute = model.str("parent_attribute", "");
        mapping.author = model.str("author", "");
        mapping.author_id_attribute = model.str("author_id_attribute", "");
    }
    return inline_html;
}

const json::Value* publisher_profile(Model& site, const std::string& field, const json::Value* profiles, bool publisher) {
    const auto* name = site.get(field);
    if (!name) return nullptr;
    const auto where = site.where() + "." + field;
    if (!publisher) refuse(where, "requires publisher articles");
    if (!name->is_string()) refuse(where, "is a profile name");
    const auto* profile = profiles ? profiles->find(name->as_string()) : nullptr;
    if (!profile) refuse(where, "names an undefined profile");
    return profile;
}

#include "spec_read.inc"

json::Value read_extraction(const json::Value& raw, const std::string& where, Extraction& x) {
    Model model(raw, where);
    x.title = model.strs("title");
    x.published = model.strs("published");
    x.body = model.strs("body");
    x.author = model.strs("author");
    x.drop = model.strs("drop");
    x.title_strip = model.strs("title_strip");
    x.published_pattern = model.str("published_pattern", "");
    x.author_pattern = model.str("author_pattern", "");
    x.body_redact = model.strs("body_redact");
    x.redact_with = model.str("redact_with", "[redacted]");
    x.timezone = model.str("timezone", "UTC");
    x.language = model.str("language", "");
    x.min_body_chars = static_cast<int>(model.integer("min_body_chars", 0, 0));
    for (const auto* list : {&x.title, &x.published, &x.body, &x.author, &x.drop})
        check_selectors(*list, where);
    check_patterns(x.title_strip, where);
    check_patterns(x.body_redact, where);
    if (!x.published_pattern.empty()) check_patterns({x.published_pattern}, where + ".published_pattern");
    if (!x.author_pattern.empty()) check_patterns({x.author_pattern}, where + ".author_pattern");
    check_zone(x.timezone, where + ".timezone");
    read_reading(model, x);
    model.finish();
    x.revision = sha256_hex(canonical_bytes(model.out()));
    return model.out();
}

json::Value read_pace(const json::Value& raw, const std::string& where, Pace& pace, bool v2) {
    Model pm(raw, where);
    for (const char* key : {"backoff_multiplier", "retry_backoff_seconds", "retry_jitter_seconds", "host_requests"})
        if (!v2 && raw.has(key)) refuse(where + "." + key, "requires ghimera.watch/2");
    if (pm.get("backoff_multiplier")) pace.backoff_multiplier = pm.flt("backoff_multiplier", 2, 1, true, 10);
    if (pm.get("retry_backoff_seconds")) pace.retry_backoff = pm.flt("retry_backoff_seconds", 0, 0, true, 300);
    if (pm.get("retry_jitter_seconds")) pace.retry_jitter = pm.flt("retry_jitter_seconds", 0, 0, true, 300);
    if (pm.get("host_requests")) pace.host_requests = static_cast<int>(pm.integer("host_requests", 1, 1, 8));
    pace.min_delay = pm.flt("min_delay_seconds", 4.0, 1.0, true);
    pace.max_delay = pm.flt("max_delay_seconds", 9.0, 1.0, true);
    pace.hourly_cap = static_cast<int>(pm.integer("hourly_cap", 240, 1));
    pace.backoff = pm.flt("backoff_seconds", 60.0, 0.0, false);
    pace.backoff_max = pm.flt("backoff_max_seconds", 1800.0, 0.0, false);
    pace.throttle_statuses = pm.ints("throttle_statuses", {429, 503});
    pace.respect_retry_after = pm.boolean("respect_retry_after", true);
    pace.max_retries = static_cast<int>(pm.integer("max_retries", 2, 0, 5));
    pace.blocked_retry = pm.flt("blocked_retry_seconds", 21600.0, 60.0, true);
    if (pace.max_delay < pace.min_delay) refuse(where, "max_delay_seconds is below min_delay_seconds");
    if (pace.backoff_max < pace.backoff) refuse(where, "backoff_max_seconds is below backoff_seconds");
    pm.finish();
    return pm.out();
}

#include "spec_thread.inc"

Site read_site(const json::Value& raw, const std::string& where, bool v2, bool publisher,
               const json::Value* extraction_profiles, const json::Value* comment_profiles, json::Value& out) {
    Model m(raw, where);
    Site s;
    s.site_id = m.str("site_id", "", true);
    if (!id_pattern().search(s.site_id)) refuse(where + ".site_id", "'" + s.site_id + "' is not one path segment");
    std::string w = where + "[" + s.site_id + "]";
    if (!raw.find("hosts")) refuse(w + ".hosts", "is required");
    s.hosts = m.strs("hosts");
    {
        const json::Value* seeds = m.get("seeds");
        if (!seeds || !seeds->is_array() || seeds->as_array().empty()) refuse(w + ".seeds", "names at least one seed");
        json::Value arr = json::Value::array();
        int i = 0;
        for (const auto& seed : seeds->as_array()) {
            json::Value seed_out;
            s.seeds.push_back(read_seed(seed, w + ".seeds[" + std::to_string(i++) + "]", seed_out, v2));
            arr.push(seed_out);
        }
        m.put("seeds", arr);
    }
    s.follow = m.strs("follow");
    s.stop = m.strs("stop");
    s.paginate = m.strs("paginate");
    s.paginate_order = m.literal("paginate_order", "ascending", {"ascending", "descending"});
    if (raw.has("paginate_query_parameter")) {
        const auto field = w + ".paginate_query_parameter";
        if (!v2) refuse(field, "requires ghimera.watch/2");
        s.paginate_query_parameter = m.str("paginate_query_parameter", "");
        if (!s.paginate_query_parameter.empty()) {
            static const Regex parameter(R"(\A[A-Za-z0-9._~-]+\z)");
            if (!parameter.search(s.paginate_query_parameter)) refuse(field, "names an unreserved URL query key");
            if (s.paginate.empty() || std::none_of(s.seeds.begin(), s.seeds.end(), [](const Seed& seed) {
                    return seed.kind == "list";
                })) refuse(field, "requires a list seed and paginate patterns");
        }
    }
    s.terms = m.strs("terms");
    s.max_pages_per_run = static_cast<int>(m.integer("max_pages_per_run", 3, 1, 200));
    s.backfill_pages_per_run = static_cast<int>(m.integer("backfill_pages_per_run", 0, 0, 200));
    s.max_items_per_run = static_cast<int>(m.integer("max_items_per_run", 60, 1, 5000));
    s.revisit_after_seconds = m.ints("revisit_after_seconds", {});
    s.item_id_pattern = m.str("item_id_pattern", "");
    {
        const json::Value* c = m.get("cookies");
        json::Value obj = json::Value::object();
        if (c) {
            if (!c->is_object()) refuse(w + ".cookies", "is a table of strings");
            for (const auto& [k, v] : c->members()) {
                if (!v.is_string()) refuse(w + ".cookies." + k, "is a string");
                s.cookies.emplace_back(k, v.as_string());
                obj.set(k, v.as_string());
            }
        }
        m.put("cookies", obj);
    }
    s.cookie_reason = m.str("cookie_reason", "");
    read_reach(raw, m, s, w, v2, publisher);
    read_fetching(raw, m, s, w, v2);
    if (raw.has("render_html")) {
        if (!v2) refuse(w + ".render_html", "requires ghimera.watch/2");
        s.render_html = m.boolean("render_html", false);
    }
    if (const auto* rules = m.get("dynamic")) {
        Model d(*rules, w + ".dynamic");
        auto& policy = s.dynamic.emplace();
        policy.action = d.literal("action", "scroll", {"scroll", "load_more"});
        const auto selector = [&](const std::string& name, const std::string& fallback = "") {
            const auto css = d.str(name, fallback);
            if (!css.empty() && (css.size() > 512 || starts_with(css, "xpath:") || !check_selector(css).empty()))
                refuse(w + ".dynamic." + name, "expected a supported CSS selector");
            return css;
        };
        policy.rows = selector("rows", "a[href]");
        policy.control = selector("control");
        policy.container = selector("container");
        policy.frame = selector("frame");
        policy.shadow = selector("shadow");
        policy.complete = selector("complete");
        policy.max_actions = static_cast<int>(d.integer("max_actions", 10, 1, 50));
        policy.max_idle = static_cast<int>(d.integer("max_idle", 2, 1, 10));
        policy.wait_ms = static_cast<int>(d.integer("wait_ms", 1000, 50, 10000));
        policy.settle_ms = static_cast<int>(d.integer("settle_ms", 100, 10, policy.wait_ms));
        policy.max_rows = static_cast<int>(d.integer("max_rows", 1000, 1, 10000));
        if (policy.rows.empty() || (policy.action == "load_more") != !policy.control.empty() ||
            (!policy.control.empty() && !policy.container.empty()))
            refuse(w + ".dynamic", "use rows and either load_more with a button control or scroll with an optional container");
        d.finish();
        m.put("dynamic", d.out());
    }
    if (raw.has("document_config_sha256")) {
        if (!v2) refuse(w + ".document_config_sha256", "requires ghimera.watch/2");
        s.document_config_sha256 = m.str("document_config_sha256", "");
        if (!Regex(R"(\A[0-9a-f]{64}\z)").search(s.document_config_sha256))
            refuse(w + ".document_config_sha256", "requires the document policy digest");
    }
    {
        const json::Value* r = m.get("robots");
        json::Value empty = json::Value::object();
        Model rm(r ? *r : empty, w + ".robots");
        s.robots.mode = rm.literal("mode", "honor", {"honor", "override"});
        s.robots.reason = rm.str("reason", "");
        s.robots.decided_by = rm.str("decided_by", "");
        if (s.robots.mode == "override" && (py_strip(s.robots.reason).empty() || py_strip(s.robots.decided_by).empty()))
            refuse(w + ".robots", "a robots override names its reason and who decided it");
        if (rm.get("crawl_delay")) {
            if (!v2) refuse(w + ".robots.crawl_delay", "requires ghimera.watch/2");
            s.robots.crawl_delay = rm.boolean("crawl_delay", false);
        }
        read_robots_fetching(rm, s.robots, w + ".robots", v2);
        rm.finish();
        m.put("robots", rm.out());
    }
    {
        const auto* overrides = m.get("extraction");
        auto effective = json::Value::object();
        if (const auto* profile = publisher_profile(m, "publisher_extraction_profile", extraction_profiles, publisher))
            effective = *profile;
        if (overrides) {
            if (!overrides->is_object()) refuse(w + ".extraction", "is a table");
            for (const auto& [key, value] : overrides->members()) effective.set(key, value);
        }
        m.put("extraction", read_extraction(effective, w + ".extraction", s.extraction));
        if (publisher)
            for (const auto& [field, value] : effective.members())
                s.explicit_publisher_extraction_fields.push_back(field);
    }
    s.item_kind = m.str("item_kind", "article");
    if (raw.has("discord_public_paths")) {
        if (!v2) refuse(w + ".discord_public_paths", "requires ghimera.watch/2");
        s.discord_public_paths = m.strs("discord_public_paths");
    }
    if (const auto* messages = m.get("discord_messages")) {
        if (!v2) refuse(w + ".discord_messages", "requires ghimera.watch/2");
        Model dm(*messages, w + ".discord_messages");
        HtmlMessages mapping;
        read_html_messages(dm, mapping);
        if (dm.get("next")) mapping.next = dm.str("next", "", true);
        if (dm.get("reply")) mapping.reply = dm.str("reply", "", true);
        if (dm.get("reply_id_attribute")) mapping.reply_id_attribute = dm.str("reply_id_attribute", "", true);
        validate_html_messages(mapping, dm.where());
        dm.finish();
        m.put("discord_messages", dm.out());
        s.discord_messages = std::move(mapping);
    }
    const auto* inline_comments = m.get("comments");
    if (inline_comments) {
        const auto field = w + ".comments";
        if (!v2) refuse(field, "requires ghimera.watch/2");
        if (publisher) refuse(field, "use publisher_comments for publisher articles");
        Model cm(*inline_comments, field);
        PublisherComments mapping;
        if (!read_publisher_comment_layout(cm, mapping) || mapping.json || cm.get("next"))
            refuse(field, "maps comments on the same HTML page. Linked and JSON pages require publisher_comments");
        mapping.items_per_run = static_cast<int>(cm.integer("items_per_run", 60, 1, 500));
        validate_html_messages(mapping, field);
        cm.finish();
        mapping.revision = sha256_hex(canonical_bytes(cm.out()));
        m.put("comments", cm.out());
        s.publisher_comments = std::move(mapping);
    }
    const auto* comments = m.get("publisher_comments");
    const auto* comment_profile = publisher_profile(m, "publisher_comment_profile", comment_profiles, publisher);
    if (comments || comment_profile) {
        if (!publisher) refuse(w + ".publisher_comments", "requires publisher articles");
        if (comments && comments->is_bool() && !comments->as_bool()) {
            m.put("publisher_comments", *comments);
        } else {
            const auto field = w + ".publisher_comments";
            auto effective = comment_profile ? *comment_profile : json::Value::object();
            if (comments) {
                if (!comments->is_object()) refuse(field, "is a table or false");
                for (const auto& [key, value] : comments->members()) {
                    auto* shared_json = key == "json" ? effective.find("json") : nullptr;
                    if (shared_json && value.is_object()) {
                        for (const auto& [name, override_value] : value.members())
                            shared_json->set(name, override_value);
                    } else {
                        effective.set(key, value);
                    }
                }
            }
            Model cm(effective, field);
            PublisherComments mapping;
            const bool inline_html = read_publisher_comment_layout(cm, mapping);
            mapping.items_per_run = static_cast<int>(cm.integer("items_per_run", 60, 1, 500));
            if (cm.get("next") || cm.get("page_pattern") || mapping.json) {
                mapping.next = cm.str("next", "", true);
                mapping.page_pattern = cm.str("page_pattern", "", true);
                if (mapping.next.empty() || mapping.page_pattern.empty())
                    refuse(cm.where(), "comment pagination requires a next selector and a page URL pattern");
                check_patterns({mapping.page_pattern}, cm.where() + ".page_pattern");
                mapping.pages_per_run = static_cast<int>(cm.integer("pages_per_run", 2, 1, 25));
                mapping.max_pages_per_thread = static_cast<int>(cm.integer("max_pages_per_thread", 32, 1, 128));
                if (cm.get("next_attribute"))
                    mapping.next_attribute = cm.str("next_attribute", "href");
                static const Regex attribute(R"(\A[A-Za-z_][A-Za-z0-9_.-]*\z)");
                if (!attribute.search(mapping.next_attribute))
                    refuse(cm.where() + ".next_attribute", "requires an HTML attribute name");
            }
            if (inline_html) validate_html_messages(mapping, cm.where());
            else {
                if (starts_with(mapping.next, "xpath:")) refuse(cm.where(), "requires CSS selectors");
                check_selectors({mapping.next}, cm.where());
            }
            if (const auto* offsets = cm.get("revisit_after_seconds")) {
                mapping.revisit_after_seconds = cm.ints("revisit_after_seconds", {});
                if (!mapping.revisit_after_seconds.empty() && mapping.next.empty())
                    refuse(cm.where() + ".revisit_after_seconds", "requires a linked comment page");
                int64_t previous = 0;
                for (const auto& value : offsets->as_array()) {
                    const auto offset = value.as_int();
                    if (offset <= previous || offset > std::numeric_limits<int>::max())
                        refuse(cm.where() + ".revisit_after_seconds", "must contain positive, strictly increasing seconds");
                    previous = offset;
                }
            }
            cm.finish();
            mapping.revision = sha256_hex(canonical_bytes(cm.out()));
            m.put("publisher_comments", cm.out());
            s.publisher_comments = std::move(mapping);
        }
    }
    if (const json::Value* g = m.get("grounding")) {
        Model gm(*g, w + ".grounding");
        Grounding gr;
        gr.query = gm.str("query", "", true);
        size_t len = py_len(gr.query);
        if (len < 3 || len > 300) refuse(w + ".grounding.query", "is 3 to 300 characters");
        gr.max_hosts = static_cast<int>(gm.integer("max_hosts", 3, 1, 10));
        gr.max_pages = static_cast<int>(gm.integer("max_pages", 6, 1, 30));
        gr.results = static_cast<int>(gm.integer("results", 8, 1, 20));
        gm.finish();
        s.grounding = gr;
        m.put("grounding", gm.out());
    }
    // watch/2 additions; absent, they are left out of the canonical form.
    if (const json::Value* c = m.get("conversation")) {
        if (!v2) refuse(w + ".conversation", "is a ghimera.watch/2 field (set schema = \"ghimera.watch/2\")");
        Model cm(*c, w + ".conversation");
        ConversationRecipe cr;
        cr.dialect = cm.str("dialect", "", true);
        const auto* dialect = board_dialect(cr.dialect);
        if (!dialect) refuse(w + ".conversation.dialect", "use numbered_board or bbs_article");
        cr.post_items = cm.literal("post_items", "new", {"new", "none"});
        cr.max_posts = static_cast<int>(cm.integer("max_posts", 1000, 1, 20000));
        cr.incremental = cm.boolean("incremental", true);
        if (cm.get("retain_origin_evidence")) {
            cr.retain_origin_evidence = cm.boolean("retain_origin_evidence", false);
            if (cr.retain_origin_evidence && dialect->layout != ForumLayout::bbs_article)
                refuse(w + ".conversation.retain_origin_evidence", "requires the BBS article metadata reader");
        }
        // Absent, both are left out of the canonical form, so existing recipes keep their digest.
        if (cm.get("follow_growth_seconds")) {
            cr.follow_growth_seconds = static_cast<int>(cm.integer("follow_growth_seconds", 0, 600, 604800));
            if (dialect->layout != ForumLayout::numbered_board)
                refuse(w + ".conversation.follow_growth_seconds", "requires a board list with post counts (numbered_board)");
        }
        if (cm.get("growth_reads_per_run")) {
            cr.growth_reads_per_run = static_cast<int>(cm.integer("growth_reads_per_run", 20, 1, 500));
            if (!cr.follow_growth_seconds)
                refuse(w + ".conversation.growth_reads_per_run", "requires follow_growth_seconds");
        }
        cm.finish();
        s.conversation = cr;
        m.put("conversation", cm.out());
    }
    if (const auto* t = m.get("thread")) {
        const auto field = w + ".thread";
        if (!v2) refuse(field, "requires ghimera.watch/2");
        if (publisher) refuse(field, "is for forums and comment sites; news articles use publisher_comments");
        if (s.conversation) refuse(field, "replaces conversation; name one of them");
        m.put("thread", read_thread(*t, field, s));
    }
    if (const json::Value* t = m.get("terms_decision")) {
        if (!v2) refuse(w + ".terms_decision", "is a ghimera.watch/2 field (set schema = \"ghimera.watch/2\")");
        if (!t->is_string() || t->as_string().empty()) refuse(w + ".terms_decision", "names a decision id");
        s.terms_decision = t->as_string();
        m.put("terms_decision", s.terms_decision);
    }
    if (const auto* media = m.get("media")) {
        if (!v2) refuse(w + ".media", "requires ghimera.watch/2");
        Model mm(*media, w + ".media");
        s.media.capture = mm.boolean("capture", false);
        s.media.max_positions = static_cast<int>(mm.integer("max_positions", 24, 1, 128));
        s.media.hosts = mm.strs("hosts");
        s.media.kinds = mm.strs("kinds");
        for (const auto& kind : s.media.kinds) {
            if (kind != "image" && kind != "gif" && kind != "video" && kind != "audio")
                refuse(w + ".media.kinds", "names image, gif, video, or audio");
        }
        if (const auto* pictures = mm.get("pictures")) {
            json::Value rules;
            s.media.pictures = read_pictures(*pictures, w + ".media.pictures", rules);
            mm.put("pictures", rules);
            if (!s.media.capture) refuse(w + ".media.pictures", "requires capture = true");
        }
        if (s.media.capture && s.conversation && s.conversation->post_items == "none")
            refuse(w + ".media", "forum capture requires post items");
        mm.finish();
        m.put("media", mm.out());
    }
    // validators
    if (const auto* value = m.get("first_alert")) {
        if (!v2) refuse(w, "First Alert requires watch/2");
        Model alert(*value, w + ".first_alert");
        FirstAlertRecipe config;
        config.provider = alert.literal("provider", "", {"usgs", "gdacs", "jma", "jtwc", "ioda", "cloudflare", "wikimedia_views", "wikimedia_edits", "adsblol", "aisstream"}, true);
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
            if (!bbox->is_array() || bbox->as_array().size() != 4) refuse(select.where(), "bbox needs four coordinates");
            for (const auto& coordinate : bbox->as_array()) {
                if (!coordinate.is_number() || !std::isfinite(coordinate.as_number())) refuse(select.where(), "bbox needs finite coordinates");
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
        if (config.provider == "ioda" && (url.find("{since}") == std::string::npos || url.find("{until}") == std::string::npos ||
            url_split(config.reference_url).scheme != "https" || public_http_host(config.reference_url).empty()))
            refuse(alert.where(), "IODA requires a window template and its public reference URL");
        static const Regex env(R"(\A[A-Z_][A-Z0-9_]{0,127}\z)");
        if (config.provider == "cloudflare" ? !env.search(config.credential_env) : !config.credential_env.empty())
            refuse(alert.where(), "only Cloudflare requires an explicit environment credential binding");
        if (const auto* views = alert.get("pageviews")) {
            if (config.provider != "wikimedia_views") refuse(alert.where(), "pageviews settings require wikimedia_views");
            Model params(*views, alert.where() + ".pageviews");
            FirstAlertRecipe::Pageviews pageviews;
            const auto start = params.str("hourly_start", "", true);
            const auto hour = pageview_hour(start);
            const std::string_view directives = "YmdH";
            if (!hour || !std::all_of(directives.begin(), directives.end(), [&](char code) {
                    return url.find(std::string{"%"} + code) != std::string::npos;
                })) refuse(params.where(), "pageviews requires an exact UTC hour and a year, month, day and hour URL template");
            pageviews.hourly_start = *hour;
            pageviews.max_uncompressed_bytes = params.integer("max_uncompressed_bytes", 0, 1, 1LL << 36);
            read_wikimedia_spikes(params, pageviews);
            params.finish();
            alert.put("pageviews", params.out());
            config.pageviews = std::move(pageviews);
        } else if (config.provider == "wikimedia_views") refuse(alert.where(), "wikimedia_views requires pageviews settings");
        if (const auto* edits = alert.get("wikimedia_edits")) {
            if (config.provider != "wikimedia_edits") refuse(alert.where(), "edit stream settings require wikimedia_edits");
            Model params(*edits, alert.where() + ".wikimedia_edits");
            FirstAlertRecipe::WikimediaEdits stream;
            read_wikimedia_spikes(params, stream);
            stream.window_seconds = static_cast<int>(params.integer("window_seconds", 0, 1, 86400));
            stream.stream_seconds = static_cast<int>(params.integer("stream_seconds", 0, 1, 86400));
            stream.max_window_events = static_cast<int>(params.integer("max_window_events", 0, 1, 1'000'000));
            const auto windows = stream.stream_seconds / stream.window_seconds;
            if (windows < stream.baseline_windows + 2 || 1LL * windows * stream.max_window_events > 1'000'000)
                refuse(params.where(), "stream must cover baseline and scoring, with at most one million selected events across its windows");
            params.finish();
            alert.put("wikimedia_edits", params.out());
            config.wikimedia_edits = std::move(stream);
        } else if (config.provider == "wikimedia_edits") refuse(alert.where(), "wikimedia_edits requires stream settings");
        const bool movement_provider = config.provider == "adsblol" || config.provider == "aisstream";
        if (const auto* movement = alert.get("movement")) {
            if (!movement_provider || url_split(config.reference_url).scheme != "https" ||
                public_http_host(config.reference_url).empty() || url_split(config.reference_url).has_fragment)
                refuse(alert.where(), "movement routes require a public HTTPS attribution URL and movement settings");
            Model params(*movement, alert.where() + ".movement");
            config.movement = read_movement(params);
            params.finish();
            alert.put("movement", params.out());
        } else if (movement_provider) refuse(alert.where(), "movement providers require movement settings");
        if (const auto* maritime = alert.get("aisstream")) {
            if (config.provider != "aisstream") refuse(alert.where(), "stream settings require aisstream");
            Model params(*maritime, alert.where() + ".aisstream");
            FirstAlertRecipe::Maritime stream;
            stream.stream_seconds = static_cast<int>(params.integer("stream_seconds", 0, 1, 3600));
            stream.max_reports = static_cast<int>(params.integer("max_reports", 0, 1, 100000));
            static const Regex mmsi(R"(\A[0-9]{9}\z)");
            const auto& ids = config.movement->watchlist;
            if (ids.size() > 200 || std::any_of(ids.begin(), ids.end(), [&](const auto& id) { return !mmsi.search(id); }))
                refuse(params.where(), "AISStream accepts at most 200 nine-digit watchlist entries");
            params.finish();
            alert.put("aisstream", params.out());
            config.maritime = stream;
        } else if (config.provider == "aisstream") refuse(alert.where(), "aisstream requires stream settings");
        alert.finish();
        m.put("first_alert", alert.out());
        s.first_alert = std::move(config);
    }
    if (const auto* value = m.get("naver")) {
        if (!v2) refuse(w, "Naver requires watch/2");
        Model nav(*value, w + ".naver");
        NaverRecipe n;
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
            NaverCommentRecipe comments;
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
                (!comments.replies_url.empty() && (comments.replies_url.find("{parent}") == std::string::npos || comments.reply_count.empty())))
                refuse(cm.where(), "comment endpoints require post or reply-parent identity and a reply count for separate pages");
            if ((!comments.next.empty() && !comments.total_pages.empty()) ||
                ((!comments.next.empty() || !comments.total_pages.empty()) &&
                 (comments.list_url.find("{cursor}") == std::string::npos ||
                  (!comments.replies_url.empty() && comments.replies_url.find("{cursor}") == std::string::npos))))
                refuse(cm.where(), "choose one pagination field and provide cursor placeholders");
            static const Regex field(R"(\A[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*\z)");
            for (const auto* path : {&comments.rows, &comments.id, &comments.body, &comments.parent, &comments.author_id,
                                    &comments.author_name, &comments.published, &comments.next, &comments.total_pages,
                                    &comments.inline_replies, &comments.reply_count})
                if (!path->empty() && !field.search(*path)) refuse(cm.where(), "comment fields use dotted object paths");
            static const Regex first_page(R"(\A[0-9]{1,8}\z)");
            if (!comments.total_pages.empty() && !first_page.search(comments.first))
                refuse(cm.where(), "page-number pagination requires a numeric first page");
            if (comments.revisit_after_seconds.size() > 20 ||
                !std::is_sorted(comments.revisit_after_seconds.begin(), comments.revisit_after_seconds.end()) ||
                std::adjacent_find(comments.revisit_after_seconds.begin(), comments.revisit_after_seconds.end()) != comments.revisit_after_seconds.end() ||
                (!comments.revisit_after_seconds.empty() && comments.revisit_after_seconds.front() <= 0))
                refuse(cm.where(), "comment revisit offsets must be positive, increasing, and limited to twenty");
            cm.finish();
            nav.put("comments", cm.out());
            n.comments = std::move(comments);
        }
        check_patterns({n.lead_pattern, n.next_pattern}, nav.where());
        const Regex lead(n.lead_pattern);
        if (!lead.has_group("owner") || !lead.has_group("post")) refuse(nav.where(), "lead pattern requires owner and post groups");
        if (!n.next_pattern.empty() && !Regex(n.next_pattern).has_group("next")) refuse(nav.where(), "next pattern requires a next group");
        for (const auto* endpoint : {&n.public_url, &n.article_url, &n.community_url, &n.cafe_home_url, &n.reactions_url, &n.rss_url}) {
            if (endpoint->empty()) continue;
            const auto parsed = url_split(*endpoint);
            if (parsed.scheme != "https" || !s.allows(public_http_host(*endpoint)) || parsed.netloc.find('{') != std::string::npos)
                refuse(nav.where(), "Naver endpoints require a listed HTTPS origin and no authority template");
        }
        if (n.public_url.find("{owner}") == std::string::npos || n.public_url.find("{post}") == std::string::npos ||
            n.article_url.find("{post}") == std::string::npos ||
            (n.kind == "cafe" ? n.article_url.find("{club}") == std::string::npos || n.cafe_home_url.empty() :
                                n.article_url.find("{owner}") == std::string::npos))
            refuse(nav.where(), "Naver article endpoints require their identity placeholders");
        if (!s.cookies.empty()) refuse(nav.where(), "Naver public routes do not accept cookies");
        if ((!n.rss_url.empty() && (n.kind != "blog" || n.rss_url.find("{owner}") == std::string::npos)) ||
            (!n.rss_owners.empty() && n.rss_url.empty())) refuse(nav.where(), "the blog watchlist requires an RSS endpoint template");
        static const Regex blog_owner(R"(\A[a-zA-Z0-9_-]{3,40}\z)");
        for (const auto& owner : n.rss_owners)
            if (!blog_owner.search(owner)) refuse(nav.where(), "invalid blog watch ID");
        nav.finish();
        m.put("naver", nav.out());
        s.naver = std::move(n);
    }
    check_patterns(s.follow, w + ".follow");
    check_patterns(s.stop, w + ".stop");
    check_patterns(s.paginate, w + ".paginate");
    static const Regex host("\\A[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?(?:\\.[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?)+\\Z");
    for (const auto* hosts : {&s.hosts, &s.media.hosts}) {
        for (const auto& h : *hosts) {
            std::string bare = starts_with(h, ".") ? h.substr(1) : h;
            if (!host.search(bare)) refuse(w + ".hosts", "host '" + h + "' is not a lower-case host name (or .domain)");
        }
    }
    for (size_t i = 0; i < s.revisit_after_seconds.size(); ++i) {
        if (s.revisit_after_seconds[i] <= 0 || (i && s.revisit_after_seconds[i] <= s.revisit_after_seconds[i - 1]))
            refuse(w + ".revisit_after_seconds", "must be positive and increasing");
    }
    if (!s.item_id_pattern.empty()) {
        check_patterns({s.item_id_pattern}, w + ".item_id_pattern");
        Regex re(s.item_id_pattern);
        if (!re.has_group("id")) refuse(w + ".item_id_pattern", "has a named group 'id'");
    }
    if (!s.cookies.empty() && py_strip(s.cookie_reason).empty())
        refuse(w, "a site that sends cookies says why (cookie_reason)");
    if (s.render_html && ((s.conversation && !s.thread) || !s.cookies.empty() || s.robots.mode != "honor" ||
        std::any_of(s.hosts.begin(), s.hosts.end(), [](const auto& host) { return starts_with(host, "."); })))
        refuse(w + ".render_html", "requires a public HTML site with exact hosts and honored robots");
    if (s.dynamic && (publisher || !s.render_html || s.render_when_needed || s.attended_browser ||
        std::any_of(s.seeds.begin(), s.seeds.end(), [](const auto& seed) { return seed.kind == "item"; }) ||
        std::count_if(s.seeds.begin(), s.seeds.end(), [](const auto& seed) { return seed.kind == "list"; }) != 1))
        refuse(w + ".dynamic", "requires render_html, one list seed and a sealed browser");
    bool needs_follow = false;
    check_reach(s, w, publisher);
    check_fetching(s, w, publisher);
    const auto settled = m.out();
    check_reading(*settled.find("extraction"), s.extraction, s, w + ".extraction", v2, publisher);
    for (const auto& seed : s.seeds) {
        if (s.render_html && seed.kind != "item" && seed.kind != "list" && seed.kind != "feed" &&
            !(publisher && seed.kind == "sitemap"))
            refuse(w + ".render_html", "supports item, list, feed and publisher sitemap seeds");
        if (!s.document_config_sha256.empty() && (s.conversation ||
            (seed.kind != "item" && seed.kind != "list" && seed.kind != "feed" &&
             seed.kind != "index" && seed.kind != "sitemap")))
            refuse(w + ".document_config_sha256", "supports document pages from item, list, feed, index and sitemap seeds");
        if ((seed.kind == "first_alert") != s.first_alert.has_value()) refuse(w, "First Alert requires an explicit provider profile");
        const bool naver_seed = starts_with(seed.kind, "naver_");
        if (naver_seed != s.naver.has_value()) refuse(w, "Naver sites use only Naver seeds");
        if (naver_seed && (url_split(seed.url).scheme != "https" || !s.allows(public_http_host(seed.url)) ||
            (seed.kind == "naver_rss" && s.naver->kind != "blog") || (seed.kind == "naver_section" && s.naver->kind != "news")))
            refuse(w, "Naver discovery requires a listed HTTPS origin and a compatible route");
        if (seed.kind == "list" || (seed.kind == "feed" && !publisher) || seed.kind == "index") needs_follow = true;
        if (seed.kind == "sitemap" && ((!publisher && !v2) || !s.allows(url_host(seed.url))))
            refuse(w, "sitemaps require ghimera.watch/2 and a declared seed host");
        if (seed.kind == "sitemap" && !publisher) needs_follow = true;
        if (seed.jetstream && (!s.allows(url_host(seed.url)) || !s.allows(url_host(seed.jetstream->profile_url)) ||
                               s.terms_decision.empty() || !s.cookies.empty()))
            refuse(w, "Jetstream requires listed endpoint hosts, a stream terms decision and no site cookies");
        if (seed.telegram && (!s.allows(url_host(seed.url)) || s.terms_decision.empty() || !s.cookies.empty()))
            refuse(w, "Telegram requires a listed policy origin, a terms decision and no site cookies");
        if (seed.youtube_atom && seed.youtube_atom->comments) {
            const auto& plan = *seed.youtube_atom->comments;
            if (!s.allows(url_host(plan.threads_url)) || !s.allows(url_host(plan.replies_url)))
                refuse(w, "YouTube comment endpoint hosts must be listed under sites.hosts");
        }
        if (seed.youtube_atom && seed.youtube_atom->enrichment) {
            const auto& plan = *seed.youtube_atom->enrichment;
            if (!s.allows(url_host(plan.videos_url)) || !s.allows(url_host(plan.channels_url)))
                refuse(w, "YouTube enrichment endpoint hosts must be listed under sites.hosts");
        }
    }
    if (inline_comments) {
        if (s.conversation || s.thread) refuse(w + ".comments", "does not fit forum. Replies are already collected as posts");
        if (s.discord_messages || s.naver || std::any_of(s.seeds.begin(), s.seeds.end(), [](const Seed& seed) {
                return reader_for(seed.kind)->kind != ReaderKind::pages;
            })) refuse(w + ".comments", "requires HTML article pages. Use the reader's own mapping for structured comments");
    }
    if (m.get("abilities")) {
        if (!v2) refuse(w + ".abilities", "requires ghimera.watch/2");
        const auto selected = m.strs("abilities");
        const auto plan = plan_abilities(s, &selected);
        json::Array ordered;
        for (const auto* rule : plan.ordered) ordered.emplace_back(rule->name);
        m.put("abilities", std::move(ordered));
    }
    if (needs_follow && s.follow.empty()) refuse(w, "a site with list, feed or index seeds names follow patterns");
    m.finish();
    out = m.out();
    return s;
}

}  // namespace

static bool lists_host(const std::vector<std::string>& hosts, const std::string& host) {
    for (const auto& allowed : hosts) {
        if (starts_with(allowed, ".")) {
            if (host == allowed.substr(1) || ends_with(host, allowed)) return true;
        } else if (host == allowed) {
            return true;
        }
    }
    return false;
}

bool Site::allows(const std::string& host) const { return lists_host(hosts, host); }

bool ElsewhereRule::permits(const std::string& host) const {
    return !lists_host(deny, host) && (allow.empty() || lists_host(allow, host));
}

bool port_allowed(const Site& site, const std::string& url) {
    const auto at = url_split(url);
    const int port = at.port() > 0 ? at.port() : at.scheme == "https" ? 443 : 80;
    return site.ports.empty() || std::find(site.ports.begin(), site.ports.end(), port) != site.ports.end();
}

static bool discord_page_path(const std::string& path) {
    static const Regex segments(R"(\A/(?:[A-Za-z0-9._~-]+/)*[A-Za-z0-9._~-]+/?\z)");
    return segments.search(path) && !ends_with(path, "/.") && !ends_with(path, "/..") &&
           path.find("/./") == std::string::npos && path.find("/../") == std::string::npos;
}

bool discord_server_pages_host(const std::string& host) {
    return host == "discord.com" || host == "www.discord.com";
}

DiscordPageAccess Site::discord_page_access(const std::string& url) const {
    const auto parts = url_split(url);
    const auto host = public_http_host(url);
    if (parts.scheme != "https" || host.empty() || !allows(host) || !discord_page_path(parts.path))
        return DiscordPageAccess::out_of_scope;
    const bool server_pages = discord_server_pages_host(host);
    if (server_pages) {
        if (!starts_with(parts.path, "/servers/")) return DiscordPageAccess::out_of_scope;
    } else if (!ends_with(host, ".test")) {
        return DiscordPageAccess::out_of_scope;
    }
    const bool in_scope = std::any_of(discord_public_paths.begin(), discord_public_paths.end(), [&](const std::string& path) {
        if (server_pages && !starts_with(path, "/servers/")) return false;
        return parts.path == path || starts_with(parts.path, path + "/");
    });
    if (!in_scope) return DiscordPageAccess::out_of_scope;
    const auto fetch_url = url_defrag(url);
    if (std::any_of(stop.begin(), stop.end(), [&](const auto& pattern) {
        return Regex(pattern).search(fetch_url).has_value();
    })) return DiscordPageAccess::excluded;
    return DiscordPageAccess::allowed;
}

json::Value toml_to_json(const std::string& toml_text) {
    try {
        toml::table t = toml::parse(toml_text);
        return node_to_json(t);
    } catch (const toml::parse_error& e) {
        throw SpecError(std::string("TOML does not parse: ") + std::string(e.description()));
    }
}

std::string canonical_bytes(const json::Value& canonical) {
    json::DumpOptions o;
    o.sort_keys = true;
    return json::dump(canonical, o);
}

bool Spec::wants_board_origin() const {
    return output().supports_restricted_origin() && std::any_of(sites.begin(), sites.end(), [](const Site& site) {
        return site.conversation && site.conversation->retain_origin_evidence;
    });
}

Spec spec_from_value(const json::Value& raw, const std::string& path) {
    Model m(raw, "spec");
    Spec spec;
    spec.path = path;
    spec.schema = m.literal("schema", "", {"ghimera.watch/1", "ghimera.watch/2"}, true);
    bool v2 = spec.schema == "ghimera.watch/2";
    spec.watch_id = m.str("watch_id", "", true);
    if (!id_pattern().search(spec.watch_id)) refuse("spec.watch_id", "'" + spec.watch_id + "' is not one path segment");
    spec.title = m.str("title", "", true);
    spec.record_source = m.str("record_source", "", true);
    static const Regex source("\\A[a-z][a-z0-9_]{0,40}\\Z");
    if (!source.search(spec.record_source)) refuse("spec.record_source", "is not [a-z][a-z0-9_]{0,40}");
    const auto& output = spec.output();
    if (m.get("naver_max_items")) {
        if (!v2 || output.extension != RecordExtension::owner_posts) refuse("spec.naver_max_items", "requires a Naver watch/2 recipe");
        spec.naver_max_items = static_cast<int>(m.integer("naver_max_items", 0, 1, 1'000'000));
    }
    if (m.get("jetstream_shards")) {
        if (!v2 || output.extension != RecordExtension::change_stream) refuse("spec.jetstream_shards", "requires a bluesky watch/2 recipe");
        spec.jetstream_shards = m.boolean("jetstream_shards", false);
    }
    if (m.get("publisher_articles")) {
        if (!v2 || !output.published_articles())
            refuse("spec.publisher_articles", "requires an official_media or web_news watch/2 recipe");
        spec.publisher_articles = m.boolean("publisher_articles", false);
    }
    if (auto* limits = m.get("publisher_limits")) {
        if (!spec.publisher_articles) refuse("spec.publisher_limits", "requires publisher_articles");
        Model bounds(*limits, "spec.publisher_limits");
        if (!bounds.get("max_discovery_requests") || !bounds.get("max_articles"))
            refuse("spec.publisher_limits", "names max_discovery_requests and max_articles");
        spec.publisher_limits = PublisherRunLimits{
            static_cast<int>(bounds.integer("max_discovery_requests", 0, 1, 1'000'000)),
            static_cast<int>(bounds.integer("max_articles", 0, 1, 1'000'000)),
        };
        bounds.finish();
        m.put("publisher_limits", bounds.out());
    }
    const auto* extraction_profiles = m.get("publisher_extraction_profiles");
    if (extraction_profiles) {
        const std::string field = "spec.publisher_extraction_profiles";
        if (!spec.publisher_articles) refuse(field, "requires publisher articles");
        if (!extraction_profiles->is_object()) refuse(field, "is a table of extraction profiles");
        // Only the resolved per-site rules belong in the canonical recipe.
        for (const auto& [name, profile] : extraction_profiles->members()) {
            if (!id_pattern().search(name)) refuse(field, "contains an invalid profile name");
            Extraction rules;
            read_extraction(profile, field + "." + name, rules);
        }
    }
    const auto* comment_profiles = m.get("publisher_comment_profiles");
    if (comment_profiles) {
        const std::string field = "spec.publisher_comment_profiles";
        if (!spec.publisher_articles) refuse(field, "requires publisher articles");
        if (!comment_profiles->is_object()) refuse(field, "is a table of comment profiles");
        for (const auto& [name, profile] : comment_profiles->members()) {
            if (!id_pattern().search(name)) refuse(field, "contains an invalid profile name");
            Model layout(profile, field + "." + name);
            PublisherComments mapping;
            if (read_publisher_comment_layout(layout, mapping, true)) validate_html_messages(mapping, layout.where());
            layout.finish();
        }
    }
    spec.schedule = m.str("schedule", "", true);
    try {
        Cron::parse(spec.schedule);
    } catch (const std::invalid_argument& e) {
        refuse("spec.schedule", e.what());
    }
    spec.schedule_timezone = m.str("schedule_timezone", "UTC");
    check_zone(spec.schedule_timezone, "spec.schedule_timezone");
    {
        const json::Value* sites = m.get("sites");
        if (!sites || !sites->is_array() || sites->as_array().empty()) refuse("spec.sites", "names at least one site");
        json::Value arr = json::Value::array();
        std::set<std::string> ids;
        std::set<std::string> youtube_channels;
        bool jetstream = false;
        bool telegram = false;
        std::set<std::string> naver_kinds;
        int i = 0;
        // What the file says once for all its sites; a site's own word wins.
        std::vector<std::pair<const char*, json::Value>> shared;
        for (const char* key : {"route", "tor", "user_agent"})
            if (const auto* value = m.get(key)) {
                if (!v2) refuse(std::string("spec.") + key, "requires ghimera.watch/2");
                shared.emplace_back(key, *value);
            }
        for (const auto& written : sites->as_array()) {
            auto site = written;
            if (site.is_object())
                for (const auto& [key, value] : shared)
                    if (!site.has(key) && !(key == std::string("tor") && site.str("route") != "tor")) site.set(key, value);
            json::Value site_out;
            spec.sites.push_back(read_site(site, "sites[" + std::to_string(i++) + "]", v2, spec.publisher_articles,
                                          extraction_profiles, comment_profiles, site_out));
            const auto& configured = spec.sites.back();
            if (!ids.insert(configured.site_id).second) refuse("spec.sites", "site_id values repeat");
            if (output.public_paths()) {
                if (!v2 || configured.terms_decision.empty() || configured.discord_public_paths.empty())
                    refuse("spec.sites", "Discord requires public page paths and a pinned terms decision");
                for (const auto& path : configured.discord_public_paths)
                    if (!discord_page_path(path) || ends_with(path, "/"))
                        refuse("spec.sites.discord_public_paths", "name absolute path prefixes without a trailing slash");
                for (const auto& host : configured.hosts)
                    if (host.empty() || starts_with(host, "."))
                        refuse("spec.sites.hosts", "Discord public pages require exact hosts");
                if (!configured.cookies.empty() || configured.robots.mode != "honor" || configured.render_html ||
                    configured.grounding || configured.media.capture || configured.conversation ||
                    !configured.document_config_sha256.empty() || !configured.extraction.author.empty() ||
                    !configured.extraction.author_pattern.empty())
                    refuse("spec.sites", "Discord acquires unauthenticated public HTML with robots and page scope");
                if (configured.discord_messages &&
                    (configured.item_kind != "channel_message" || !configured.item_id_pattern.empty()))
                    refuse("spec.sites.discord_messages", "requires channel_message item kind and row-based identity");
            } else if (site.has("discord_public_paths") || configured.discord_messages) {
                refuse("spec.sites", "Discord public paths and message mappings require the discord source");
            }
            if (configured.naver && (output.extension != RecordExtension::owner_posts || !naver_kinds.insert(configured.naver->kind).second))
                refuse("spec.sites", "use one site per native Naver content kind under source naver");
            if (configured.first_alert && (output.extension != RecordExtension::activity || sites->size() != 1))
                refuse("spec.sites", "a First Alert provider uses a single site under source first_alert");
            if (spec.publisher_articles && (configured.conversation || configured.grounding || configured.media.capture ||
                                            !configured.item_id_pattern.empty()))
                refuse("spec.sites", "publisher article routes have URL identity and source-scoped discovery");
            if (spec.jetstream_shards && (configured.seeds.size() != 1 || !configured.seeds.front().jetstream ||
                                          !configured.seeds.front().jetstream->daily_cap))
                refuse("spec.sites", "each Jetstream shard requires one seed and an independent daily cap");
            for (const auto& seed : configured.seeds) {
                if ((output.pages == PageContract::ranked_table) != seed.ranked_chart.has_value())
                    refuse("spec.sites.seeds", "ranked_html seeds use the web_ranking source");
                if (seed.ranked_chart &&
                    (configured.seeds.size() != 1 || configured.hosts.size() != 1 ||
                     configured.hosts.front() != public_http_host(seed.url) || url_split(seed.url).scheme != "https" ||
                     url_split(seed.url).has_fragment || !configured.cookies.empty() || configured.terms_decision.empty() ||
                     configured.grounding || configured.conversation || !configured.item_id_pattern.empty() ||
                     !configured.revisit_after_seconds.empty() || !configured.follow.empty() || !configured.paginate.empty()))
                    refuse("spec.sites", "ranked charts use one pinned HTTPS page with an exact host and a source decision");
                if (output.public_paths()) {
                    if (!configured.allows_discord_public_url(seed.url))
                        refuse("spec.sites.seeds", "Discord requires a seed within the approved public page paths");
                    if (configured.discord_messages && seed.kind != "item" && seed.kind != "list")
                        refuse("spec.sites.seeds", "Discord HTML messages require item or list seeds");
                    if (configured.discord_messages && !configured.discord_messages->next.empty() && seed.kind != "item")
                        refuse("spec.sites.seeds", "Discord message pagination starts from pinned item pages");
                    if (seed.kind != "item" && seed.kind != "list" &&
                        !(seed.kind == "api" && seed.api->credential_env.empty() &&
                          seed.records->author_id.empty() && seed.records->author_name.empty()))
                        refuse("spec.sites.seeds", "Discord uses public HTML or unauthenticated structured replay");
                }
                if (seed.kind == "artifact") artifacts::check_site(spec, configured, seed);
                if (seed.records && !seed.records->withdrawal_field.empty() && output.withdrawals != Withdrawal::mapped_api)
                    refuse("spec.record_source", "the explicit API withdrawal mapping requires discord");
                if (spec.publisher_articles && seed.kind != "list" && seed.kind != "feed" && seed.kind != "sitemap" && seed.kind != "item")
                    refuse("spec.sites", "publisher articles use list, feed, sitemap or item seeds");
                if (seed.telegram) {
                    if (telegram || output.extension != RecordExtension::channel_session)
                        refuse("spec.sites", "one Telegram session seed per telegram watch");
                    telegram = true;
                }
                if (seed.jetstream) {
                    if (output.extension != RecordExtension::change_stream || (jetstream && !spec.jetstream_shards))
                        refuse("spec.sites", "multiple Jetstream shards require jetstream_shards = true on a bluesky watch");
                    jetstream = true;
                    if (seed.jetstream->daily_cap && !spec.jetstream_shards &&
                        (sites->size() != 1 || configured.seeds.size() != 1))
                        refuse("spec.sites", "an independent Jetstream daily cap requires a dedicated watch");
                }
                if (!seed.youtube_atom) continue;
                if (output.extension != RecordExtension::channel_feed)
                    refuse("spec.record_source", "YouTube Atom publishes under the youtube source");
                if (!youtube_channels.insert(seed.youtube_atom->channel_id).second)
                    refuse("spec.sites", "YouTube Atom channel IDs repeat");
            }
            arr.push(site_out);
        }
        m.put("sites", arr);
    }
    {
        const json::Value* p = m.get("pace");
        const auto shared = read_pace(p ? *p : json::Value::object(), "pace", spec.pace, v2);
        m.put("pace", shared);
        for (auto& site : spec.sites) {
            if (!site.pace_overrides.is_object()) continue;
            auto own = shared;  // what a site does not say, it takes from the file
            for (const auto& [key, value] : site.pace_overrides.members()) own.set(key, value);
            read_pace(own, "sites[" + site.site_id + "].pace", site.pace.emplace(), v2);
        }
    }
    if (const auto* same = m.get("duplicates")) {
        if (!v2) refuse("duplicates", "requires ghimera.watch/2");
        json::Value rules;
        spec.duplicates = read_duplicates(*same, rules);
        m.put("duplicates", rules);
    }
    spec.impersonation_profile = m.str("impersonation_profile", "chrome145");
    if (!impersonation_profile_known(spec.impersonation_profile))
        refuse("spec.impersonation_profile", "'" + spec.impersonation_profile + "' is not a browser this build can present itself as; use one like chrome145, firefox147 or safari26_0");
    spec.accept_language = m.str("accept_language", "");
    spec.timeout_seconds = m.flt("timeout_seconds", 40.0, 0.0, false, 600.0);
    spec.max_body_bytes = m.integer("max_body_bytes", 16LL * 1024 * 1024, 1024);
    if (m.get("max_header_bytes")) {
        if (!v2) refuse("spec.max_header_bytes", "requires ghimera.watch/2");
        spec.max_header_bytes = m.integer("max_header_bytes", 0, 256, 262144);
    }
    spec.max_redirects = static_cast<int>(m.integer("max_redirects", 5, 0, 20));
    m.finish();
    spec.canonical_value = m.out();
    spec.digest = sha256_hex(canonical_bytes(spec.canonical_value));
    return spec;
}

Spec load_spec_toml(const std::string& toml_text, const std::string& path) {
    return spec_from_value(toml_to_json(toml_text), path);
}

WatchRequest watch_request_from_value(const json::Value& raw) {
    Model model(raw, "request");
    model.literal("schema", "", {"ghimera.watch-request/1"}, true);
    const auto id = model.str("request_id", "", true);
    if (id.size() > 80 || !id_pattern().search(id)) refuse("request.request_id", "is not a short path segment");
    const auto requested_by = model.str("requested_by", "", true);
    const auto reason = model.str("reason", "", true);
    if (py_strip(requested_by).empty() || py_strip(reason).empty()) refuse("request", "names who asked and why");
    const auto source = model.str("record_source", "", true);
    const auto max_items = model.integer("max_items", 100, 1, 2000);
    const auto max_pages = model.integer("max_pages_per_site", 3, 1, 50);
    const auto deadline = model.flt("deadline_seconds", 3600, 60, true, 21600);
    const auto language = model.str("language", "");
    const auto zone = model.str("timezone", "UTC");
    const auto accept_language = model.str("accept_language", "");
    model.strs("terms");
    model.strs("hosts");
    const auto terms = *model.out().find("terms");
    const auto hosts = *model.out().find("hosts");
    auto extraction = json::Value::object();
    extraction.set("timezone", zone);
    extraction.set("language", language);

    json::Array sites;
    std::map<std::string, size_t> by_host;
    auto add_seed = [&](const std::string& url, const std::string& kind, std::vector<std::string> follow) {
        const auto host = public_http_host(url);
        if (host.empty()) refuse("request", "seeds require a public HTTP(S) URL");
        auto [entry, inserted] = by_host.emplace(host, sites.size());
        if (inserted) {
            auto site = json::Value::object();
            site.set("site_id", "req." + host);
            auto allowed_hosts = hosts;
            allowed_hosts.as_array().insert(allowed_hosts.as_array().begin(), json::Value(host));
            site.set("hosts", std::move(allowed_hosts));
            site.set("seeds", json::Value::array());
            site.set("follow", json::Value::array());
            site.set("terms", terms);
            site.set("max_pages_per_run", max_pages);
            site.set("extraction", extraction);
            sites.push_back(std::move(site));
        }
        auto& site = sites[entry->second];
        auto seed = json::Value::object();
        seed.set("url", url);
        seed.set("kind", kind);
        site.find("seeds")->push(std::move(seed));
        if (kind != "item" && follow.empty()) {
            std::string escaped;
            for (char c : host) {
                if (c == '.' || c == '-') escaped += '\\';
                escaped += c;
            }
            follow.push_back("^https?://" + escaped + "/.");
        }
        for (auto& pattern : follow) site.find("follow")->push(std::move(pattern));
    };
    for (const auto& url : model.strs("urls")) add_seed(url, "item", {});
    if (const auto* lists = model.get("lists")) {
        if (!lists->is_array()) refuse("request.lists", "is a list");
        for (const auto& list : lists->as_array()) {
            Model seed(list, "request.lists");
            const auto url = seed.str("url", "", true);
            const auto kind = seed.literal("kind", "list", {"list", "feed"});
            auto follow = seed.strs("follow");
            seed.finish();
            add_seed(url, kind, std::move(follow));
        }
    }
    model.finish();
    if (sites.empty()) refuse("request", "names at least one URL or list");
    const auto share = std::max(1LL, max_items / static_cast<long long>(sites.size()));
    for (auto& site : sites) site.set("max_items_per_run", share);
    auto recipe = json::Value::object();
    recipe.set("schema", "ghimera.watch/1");
    recipe.set("watch_id", "req-" + id);
    recipe.set("title", "on-demand: " + py_prefix(reason, 120));
    recipe.set("record_source", source);
    recipe.set("schedule", "0 0 1 1 *");
    recipe.set("sites", std::move(sites));
    recipe.set("accept_language", accept_language);
    return {id, requested_by, spec_from_value(recipe), deadline, static_cast<int>(max_items)};
}

Spec load_spec_file(const std::string& path, size_t max_bytes) {
    std::string text = read_file(path);
    if (text.size() > max_bytes)
        throw SpecError("watch spec " + path + " is " + std::to_string(text.size()) + " bytes, over " +
                        std::to_string(max_bytes));
    return load_spec_toml(text, path);
}

}  // namespace ghn
