// ghimera.watch/1 specs (byte-identical canonical form and digest to the Python core) and
// ghimera.watch/2, the superset: /1 plus [sites.conversation] and a site's terms_decision.
#pragma once
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "language.hpp"
#include "revisit.hpp"

namespace ghn {

struct Pace {
    double min_delay = 4.0, max_delay = 9.0;
    int hourly_cap = 240;
    double backoff = 60.0, backoff_max = 1800.0;
    std::vector<int> throttle_statuses{429, 503};
    bool respect_retry_after = true;
    int max_retries = 2;
    double blocked_retry = 21600.0;
    double backoff_multiplier = 2.0;
    double retry_backoff = 0, retry_jitter = 0;  // a longer wait before asking again after a failure
    int host_requests = 1;                       // to one host at the same time
    bool operator==(const Pace&) const = default;
    // Requests per second at this pace, as provenance.rate records it.
    double rate() const { return 2.0 / (min_delay + max_delay); }
};

struct RecordsMapping {
    std::string path, id, title, body, url, event_start, event_end, published, organiser, date_zone;
    std::string format;  // "", "json", "csv"
    std::vector<std::string> require;
    bool has_require = false;
    bool api_rows = false;
    std::string author_id, author_name, author_scope, post_id, parent_id, parent_record_key, root_id, post_kind, links_path;
    std::string withdrawal_field;
};

struct RankedChartMapping {
    std::string kind, name, rows, rank, headline, platform, heat, date;
    int min_rows = 1;
};

struct ApiRecipe {
    std::string cursor_path, cursor_parameter, cursor_error_path;
    std::string credential_env, credential_header, credential_prefix;
    std::string quota_scope, quota_timezone = "UTC", quota_error_path;
    std::vector<std::string> quota_errors, cursor_errors;
    int daily_units = 0, request_units = 1, reserve_units = 0;
    std::string pagination = "cursor", children_path;
    int max_children = 1000, max_stale_pages = 0;
    bool public_cursor = false;
    bool operator==(const ApiRecipe&) const = default;
};

struct YoutubeCommentsRecipe {
    std::string threads_url, replies_url, terms_decision;
    ApiRecipe api;
    std::vector<int> offsets_seconds;
    int pages_per_visit, reply_pages_per_visit, videos_per_run, backfill_seconds, items_per_run;
    bool priority = false;
};

struct YoutubeAtomRecipe {
    std::string channel_id, canonical_origin;
    std::optional<YoutubeCommentsRecipe> comments;
    struct VideoRecipe {
        std::string videos_url, channels_url, terms_decision;
        ApiRecipe api;
        int channel_cache_seconds = 86400, batches_per_run = 4;
        bool operator==(const VideoRecipe&) const = default;
    };
    std::optional<VideoRecipe> enrichment;
};

struct JetstreamRecipe {
    std::string profile_url, profile_terms_decision, canonical_origin;
    std::vector<std::string> actors, languages, body_patterns, keywords;
    int lookback_seconds, events_per_run, duration_seconds, idle_seconds;
    std::optional<int> daily_cap;  // independent UTC allowance for a standing shard
    bool allow_unfiltered = false;
    bool require_reported_place = false;
};

struct TelegramRecipe {
    std::string binding, canonical_origin;
    std::vector<std::string> channels;
    int duration_seconds, rpc_per_run;
    bool audio = false;
};

struct FirstAlertRecipe {
    struct WikimediaSpikes {
        std::string article_url;
        int baseline_windows = 0;
        long long absolute_floor = 0;
        double multiplier = 0;
        std::vector<std::pair<std::string, std::string>> pages;
    };
    struct Pageviews : WikimediaSpikes {
        long long hourly_start = 0, max_uncompressed_bytes = 0;
    };
    struct WikimediaEdits : WikimediaSpikes {
        int window_seconds = 0, stream_seconds = 0, max_window_events = 0;
    };
    struct Movement {
        struct Region {
            std::string name, country;
            double south, west, north, east;
            bool contains(double latitude, double longitude) const;
        };
        std::vector<Region> regions;
        std::vector<std::string> watchlist;
        double stale_seconds = 0, state_retention_seconds = 0;
        size_t max_entities = 0;
    };
    std::string provider, reference_url, credential_env;
    int daily_cap = 1000, max_history = 100000, lookback_seconds = 86400, page_size = 500, max_pages = 10;
    std::optional<Pageviews> pageviews;
    std::optional<WikimediaEdits> wikimedia_edits;
    std::optional<Movement> movement;
    struct Maritime {
        int stream_seconds = 0, max_reports = 0;
    };
    std::optional<Maritime> maritime;
    std::vector<std::string> watchlist, languages, countries, keywords;
    std::vector<double> bbox;
};

struct NaverCommentRecipe {
    std::string list_url, replies_url, permalink;
    std::string rows, id, body, parent, author_id, author_name, published, next, total_pages, inline_replies, reply_count;
    std::string body_format = "text", timezone = "Asia/Seoul", first = "1";
    std::vector<int> revisit_after_seconds;
    int pages_per_run = 20, items_per_run = 100, visits_per_run = 20;
    int backfill_seconds = 86400;
    long long max_page_bytes = 2 * 1024 * 1024;
};

struct NaverRecipe {
    std::string kind, lead_pattern, next_pattern, public_url, article_url, author_scope;
    std::string community_url, cafe_home_url, reactions_url;
    std::string rss_url;
    std::vector<std::string> rss_owners;
    int search_pages = 5, max_attempts = 5, seen_retention_days = 30;
    int rss_refresh_seconds = 3600, rss_per_run = 600, max_watch_blogs = 5000;
    std::optional<NaverCommentRecipe> comments;
};

// Which hosts off a site's own list may be read. Each still needs a recorded terms decision.
struct ElsewhereRule {
    std::vector<std::string> allow, deny;  // no allow list: any host
    int max_new_hosts = 5;                 // per run
    bool permits(const std::string& host) const;
};

// Where a JSON API's answer names addresses, and what they are to the page asked for.
struct ApiLinks {
    std::string relation;  // result, references, cited_by, pagination
    std::vector<std::string> rows, url, title, content, date, id;
    std::string address;   // builds the address from a value, as https://api.example.org/works/{value}
};

struct Seed {
    std::string url, kind = "list";
    std::string naver_query;
    std::string query;  // search: what to ask; its answers are leads for this site, and for others with open_web
    int results = 10, every_seconds = 21600;
    std::string language;                    // search: ask in this language
    std::optional<ElsewhereRule> elsewhere;  // search: open_web, keep answers on other hosts too
    std::string index_pointer_pattern, index_delimiter = "\t";
    int index_url_column = 4, index_window_minutes = 0, index_backfill_windows = 0, index_files_per_run = 4;
    json::Value artifact;  // canonical settings for a fixed original and its approved dependencies
    std::optional<RecordsMapping> records;
    std::optional<RankedChartMapping> ranked_chart;
    std::optional<ApiRecipe> api;
    std::optional<YoutubeAtomRecipe> youtube_atom;
    std::optional<JetstreamRecipe> jetstream;
    std::optional<TelegramRecipe> telegram;
    std::vector<ApiLinks> links;  // json
    std::string title;            // json: what the kept document is called
    bool keep_document = false;   // feed and json: the list itself is an item too
    bool attachments = false;     // feed: its enclosures are followed like its pages

    bool lists_entries() const { return kind == "feed" || kind == "json"; }
};

struct Robots {
    std::string mode = "honor", reason, decided_by;
    bool crawl_delay = false;  // wait as long as the site's robots.txt asks between requests
    std::string name = "ghimera";
    int cache_seconds = 3600;
    bool closed_when_refused = false;  // a 401 or 403 for robots.txt closes the site
};

struct TorRules {
    bool open_web = true, onion = true;  // what kinds of site may be read through Tor
    bool cross_network_redirects = true;
    bool fresh_circuit = false;
    bool check_address = true;           // look the name up through Tor first, and refuse a private address
    double connect_timeout = 20;
    bool operator==(const TorRules&) const = default;
};

// The second reader: scores each block, leaves clutter out and writes Markdown.
struct StrongReader {
    bool always = false;  // else only for pages the plain reader finds thin or untitled
    int min_text_chars = 400;
    double threshold = 0.35;
    bool dynamic = true;
    int min_words = 0;
    bool keep_links = false;
    double timeout_seconds = 10;
};

struct Extraction {
    std::vector<std::string> title, published, body, author, drop, title_strip, body_redact;
    std::string published_pattern, author_pattern, redact_with = "[redacted]", timezone = "UTC", language;
    int min_body_chars = 0;
    // watch/2
    std::string default_encoding;  // for pages that declare none
    std::vector<std::string> generic_body;
    std::optional<std::vector<std::string>> excluded_tags;
    int max_links = 0, max_text_chars = 0, relocate_min_percent = 0, selector_miss_limit = 0;
    long long max_input_bytes = 0;
    bool link_words = false, record_reading = false, all_date_forms = false;
    std::optional<StrongReader> strong_reader;
    std::optional<LanguageRules> detect_language;
    std::string revision;  // digest of these rules
    // Whatever cuts a page or chooses how it is read says so on the item.
    bool records_reading() const {
        return record_reading || link_words || max_links || max_text_chars || max_input_bytes || relocate_min_percent ||
               selector_miss_limit || strong_reader;
    }
};

struct HtmlMessages {
    std::string row, id_selector, id_attribute, id_pattern, body, permalink, published, next;
    std::string reply, reply_id_attribute;
    std::string parent_attribute, author, author_id_attribute;
};

struct PublisherCommentJson {
    std::string rows, id, body, parent, author_id, author_name, published, permalink, links, inline_replies;
    std::string next, cursor_parameter, host, terms_decision;
    std::string format = "json", body_format = "text";
};

struct PublisherComments : HtmlMessages {
    int items_per_run = 60;
    std::string page_pattern, revision;
    std::string next_attribute = "href";
    std::optional<PublisherCommentJson> json;
    std::vector<int> revisit_after_seconds;
    int pages_per_run = 2, max_pages_per_thread = 32;
};

struct Grounding {
    std::string query;
    int max_hosts = 3, max_pages = 6, results = 8;
};

// watch/2: a forum site is read as conversations (docs/FORUM-CONVERSATIONS.md).
struct ConversationRecipe {
    std::string dialect;           // "5ch" | "ptt"
    std::string post_items = "new";  // "new" | "none"
    int max_posts = 1000;
    bool incremental = true;
    bool retain_origin_evidence = false;
    // 5ch: read a listed thread again when its board shows more posts than were read, at most this often.
    // 0 leaves growth to revisit_after_seconds.
    int follow_growth_seconds = 0;
    int growth_reads_per_run = 20;  // per board
};

// One value in a post: where it is, and optionally the part of it to keep.
struct ThreadField {
    std::string selector;   // CSS or "xpath:..."; a dotted path when the thread is JSON
    std::string attribute;  // read this attribute in place of the text
    std::string pattern;    // keep what the pattern's groups match, joined by a space
    bool empty() const { return selector.empty() && attribute.empty(); }
};

// A forum or comment page described by a config ([sites.thread]).
struct ThreadRecipe {
    bool json = false, newest_first = false, numbered = false, body_html = false;
    std::string post, nested, title, next, pages, comments_url, list_row;
    std::string replies_to, anonymous, closed, deleted, growth;
    ThreadField id, time, author, author_id, body, parent, permalink;
    ThreadField opening_body, opening_author, opening_time;
    std::vector<std::string> drop;
    std::vector<std::pair<std::string, ThreadField>> counts;
    int first_page = 1, pages_per_visit = 5;
};

// Pictures are decoded before they are stored, and their words read ([sites.media.pictures.reading]).
struct PictureReading {
    bool words = true;
    json::Value language_routes;
    std::vector<std::string> fallback_languages;
    int page_segmentation = 11, max_words = 1000, max_chars = 20000;
    double min_word_confidence = 30;
    long long max_pixels = 20000000;
};

// Which pictures of a page to take, and from which of the addresses it declares.
struct PictureRules {
    bool best_size = true, all_declared = true;
    std::vector<std::string> srcset_attributes, url_attributes, image_types, wanted_words, skip_words;
    int max_attribute_chars = 16384, max_variants = 32, max_picture_sources = 8, max_declared_width = 4096;
    double max_declared_density = 3;
    int min_width = 0, min_height = 0;
    std::optional<PictureReading> reading;
};

struct MediaRecipe {
    bool capture = false;
    int max_positions = 24;
    std::vector<std::string> kinds, hosts;
    std::optional<PictureRules> pictures;
};

// What makes two addresses, or two texts, the same page ([duplicates]).
struct SamePage {
    std::vector<std::string> tracking_parameters, tracking_prefixes;
    std::string copies;  // "", "mark" or "hold"
    int shingle_chars = 5, max_hamming_distance = 3, min_near_chars = 100, max_index_documents = 5000, max_text_chars = 100000;
    double min_length_ratio = 0.9;
    bool canonical_link = false;  // two addresses whose pages name one address of their own host are copies
    std::string revision;
};

enum class DiscordPageAccess { allowed, excluded, out_of_scope };

// A signed-in session the owner already has: a header whose value stays in the environment.
struct SessionHeader {
    std::string name, env;
    std::vector<std::string> hosts, path_prefixes{"/"};
    bool allow_http = false;
};

struct Selection {  // what a site keeps; empty keeps everything
    std::vector<std::string> languages, keywords;
};

// What a kept page cites, and what cites it.
struct References {
    bool outside = false;   // follow read_linked matches, and citing pages, to hosts off the list
    bool cited_by = false;  // search for pages that cite a new page
    std::string query_template;
    int max_query_title_chars = 160, max_hops = 1, max_parents = 8, max_candidates_per_parent = 8, max_queued_per_run = 32;
    ElsewhereRule hosts{{}, {}, 16};
};

struct DynamicPolicy {
    std::string action, rows, control, container, frame, shadow, complete;
    int max_actions = 10, max_idle = 2, wait_ms = 1000, settle_ms = 100;
    int max_rows = 1000;
    bool operator==(const DynamicPolicy&) const = default;
};

struct Site {
    std::string site_id;
    std::vector<std::string> hosts;
    std::vector<Seed> seeds;
    std::string schedule;           // watch/2: the site's own times, in the watch's zone; empty = the watch's
    std::vector<std::string> follow, stop, paginate, terms;
    std::string paginate_order = "ascending";
    std::string paginate_query_parameter;
    int max_pages_per_run = 3, backfill_pages_per_run = 0, max_items_per_run = 60;
    std::vector<int> revisit_after_seconds;
    std::string item_id_pattern;
    std::vector<std::pair<std::string, std::string>> cookies;
    std::string cookie_reason;
    json::Value pace_overrides;     // watch/2 [sites.pace], as written
    std::optional<Pace> pace;       // the same, completed from the file's [pace]
    bool via_tor = false;           // watch/2 route = "tor"
    TorRules tor;
    std::string user_agent;
    std::vector<int> ports;                  // empty: any
    std::vector<std::string> content_types;  // empty: any
    int validator_max_age = 0;               // seconds; 0: no limit
    int max_links_per_page = 0;              // 0: all
    int linked_depth = 1;
    bool attended_browser = false;  // read pages through the browser a person keeps open
    bool render_when_needed = false;
    std::vector<SessionHeader> session_headers;
    std::string session_reason;
    std::vector<std::string> explore;      // section pages: read for links, never kept
    int explore_depth = 1;
    int discovery_depth = 0;
    AdaptiveRevisit adaptive_revisit;
    std::vector<std::string> read_linked;  // documents and pages an item links to
    std::optional<References> references;
    std::optional<Selection> selection;
    Robots robots;
    Extraction extraction;
    std::vector<std::string> explicit_publisher_extraction_fields;
    std::string item_kind = "article";
    std::optional<Grounding> grounding;
    std::optional<ConversationRecipe> conversation;
    std::optional<ThreadRecipe> thread;  // conversation.dialect "selectors"
    std::optional<NaverRecipe> naver;
    std::optional<FirstAlertRecipe> first_alert;
    MediaRecipe media;
    bool render_html = false;
    std::optional<DynamicPolicy> dynamic;
    std::string document_config_sha256;
    std::string terms_decision;  // watch/2: the decision the site is collected under
    bool elsewhere = false;      // set by the runner for pages found off a site's list, never by a recipe
    std::vector<std::string> discord_public_paths;
    std::optional<HtmlMessages> discord_messages;
    std::optional<PublisherComments> publisher_comments;

    bool allows(const std::string& host) const;
    DiscordPageAccess discord_page_access(const std::string& url) const;
    bool allows_discord_public_url(const std::string& url) const {
        return discord_page_access(url) == DiscordPageAccess::allowed;
    }
};

bool discord_server_pages_host(const std::string& host);
bool port_allowed(const Site& site, const std::string& url);

struct PublisherRunLimits {
    int max_discovery_requests, max_articles;
};

// How a source is treated beyond what its config says. The names stand here and nowhere else.
struct SourceRules {
    bool links_from_text = true;     // addresses written in a text are links too
    bool public_paths_only = false;  // a row must point to one of the site's public paths
    bool api_replay_only = false;    // its API is read from recorded answers, never asked
};

// Borrowed keys for exact state and authorization checks. A compatible
// reader or an equivalent recipe cannot stand in for a different owner.
struct SourceId {
    std::string_view name;
    bool operator==(const SourceId&) const = default;
};

struct WatchOwner {
    SourceId source;
    std::string_view watch;
    bool operator==(const WatchOwner&) const = default;
    bool matches(const json::Value& record) const {
        return source == SourceId{record.str("record_source")} && watch == record.str("watch_id");
    }
};

struct Spec {
    std::string schema, watch_id, title, record_source, schedule, schedule_timezone = "UTC";
    std::vector<Site> sites;
    Pace pace;
    std::string impersonation_profile = "chrome145", accept_language;
    double timeout_seconds = 40.0;
    long long max_body_bytes = 16LL * 1024 * 1024;
    long long max_header_bytes = 0;  // 0: libcurl's own limit
    int max_redirects = 5;
    bool jetstream_shards = false;
    bool publisher_articles = false;
    std::optional<PublisherRunLimits> publisher_limits;
    int naver_max_items = 0;
    std::optional<SamePage> duplicates;

    SourceId source_id() const { return {record_source}; }
    WatchOwner owner() const { return {source_id(), watch_id}; }

    SourceRules rules() const;
    bool wants_ptt_origin_evidence() const;

    json::Value canonical_value;  // the defaulted model dump
    std::string digest;           // sha256 of the canonical bytes
    std::string path;             // where it was loaded from, if a file
};

struct WatchRequest {
    std::string id, requested_by;
    Spec spec;
    double deadline_seconds;
    int max_items;
};

WatchRequest watch_request_from_value(const json::Value& raw);

class SpecError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Parse TOML text (or a JSON object already read from TOML) into a validated Spec.
Spec load_spec_toml(const std::string& toml_text, const std::string& path = "");
Spec load_spec_file(const std::string& path, size_t max_bytes = 1000000);
Spec spec_from_value(const json::Value& raw, const std::string& path = "");
// The canonical bytes (sorted keys, compact, UTF-8) whose sha256 is the digest.
std::string canonical_bytes(const json::Value& canonical);
// TOML text to a JSON value (tables to objects, arrays to arrays).
json::Value toml_to_json(const std::string& toml_text);

}  // namespace ghn
