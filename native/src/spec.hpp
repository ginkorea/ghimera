// ghimera.watch/1 specs (byte-identical canonical form and digest to the Python core) and
// ghimera.watch/2, the superset: /1 plus [sites.conversation] and a site's terms_decision.
#pragma once
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

struct Pace {
    double min_delay = 4.0, max_delay = 9.0;
    int hourly_cap = 240;
    double backoff = 60.0, backoff_max = 1800.0;
    std::vector<int> throttle_statuses{429, 503};
    bool respect_retry_after = true;
    int max_retries = 2;
    double blocked_retry = 21600.0;
    // Requests per second at this pace, as provenance.rate records it.
    double rate() const { return 2.0 / (min_delay + max_delay); }
};

struct RecordsMapping {
    std::string path, id, title, body, url, event_start, event_end, published, organiser, date_zone;
    std::string format;  // "", "json", "csv"
    std::vector<std::string> require;
    bool has_require = false;
};

struct Seed {
    std::string url, kind = "list";
    std::string index_pointer_pattern, index_delimiter = "\t";
    int index_url_column = 4, index_window_minutes = 0, index_backfill_windows = 0, index_files_per_run = 4;
    std::optional<RecordsMapping> records;
};

struct Robots {
    std::string mode = "honor", reason, decided_by;
};

struct Extraction {
    std::vector<std::string> title, published, body, author, drop, title_strip, body_redact;
    std::string published_pattern, author_pattern, redact_with = "[redacted]", timezone = "UTC", language;
    int min_body_chars = 0;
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
};

struct Site {
    std::string site_id;
    std::vector<std::string> hosts;
    std::vector<Seed> seeds;
    std::vector<std::string> follow, stop, paginate, terms;
    std::string paginate_order = "ascending";
    int max_pages_per_run = 3, backfill_pages_per_run = 0, max_items_per_run = 60;
    std::vector<int> revisit_after_seconds;
    std::string item_id_pattern;
    std::vector<std::pair<std::string, std::string>> cookies;
    std::string cookie_reason;
    Robots robots;
    Extraction extraction;
    std::string item_kind = "article";
    std::optional<Grounding> grounding;
    std::optional<ConversationRecipe> conversation;
    std::string terms_decision;  // watch/2: the decision the site is collected under

    bool allows(const std::string& host) const;
};

struct Spec {
    std::string schema, watch_id, title, record_source, schedule, schedule_timezone = "UTC";
    std::vector<Site> sites;
    Pace pace;
    std::string impersonation_profile = "chrome145", accept_language;
    double timeout_seconds = 40.0;
    long long max_body_bytes = 16LL * 1024 * 1024;
    int max_redirects = 5;

    json::Value canonical_value;  // the defaulted model dump
    std::string digest;           // sha256 of the canonical bytes
    std::string path;             // where it was loaded from, if a file
};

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
