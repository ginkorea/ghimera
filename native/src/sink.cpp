#include "compat/boards.hpp"
#include "sink.hpp"
#include "compat/records.hpp"
#include "record_contract.hpp"
#include "coverage.hpp"
#include "durable_links.hpp"
#include "bluesky.hpp"

#include <curl/curl.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include "private_store.hpp"

#include <algorithm>
#include <fstream>
#include <set>

#include "item.hpp"
#include "first_alert.hpp"
#include "media.hpp"
#include "naver.hpp"
#include "publisher_state.hpp"
#include "publication_feed.hpp"
#include "rx.hpp"
#include "run_reports.hpp"
#include "telegram.hpp"
#include "util.hpp"
#include "url.hpp"
#include "youtube.hpp"

namespace ghn {

std::string batch_key(const std::string& prefix, const std::string& source, const std::string& day_path,
                      const std::string& collector, const std::string& batch) {
    static const Regex name("\\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\\z");
    if (!name.search(collector) || !name.search(batch)) throw SinkRefused("invalid_name", "collector and batch are [A-Za-z0-9_-]");
    if (!prefix.empty() && prefix.back() != '/') throw SinkRefused("invalid_name", "prefix is empty or ends in '/'");
    return prefix + source + "/" + day_path + "/" + collector + "." + batch + ".items.jsonl.gz";
}

namespace {

auto delivery_identity(const json::Value& item) {
    return std::make_pair(item.str("item_id"), item.integer("version"));
}

bool has_board_origin(const json::Value& row) {
    const auto* provider = row.find("provider_record");
    return provider && provider->has(compat::boards::origin);
}

std::string original_digest(const json::Value& row) {
    const auto* raw = row.find("provider_record")->find("raw");
    return raw ? raw->str("sha256") : "";
}

std::vector<std::string> put_headers(const std::string& digest, const std::string& content_type, const std::string& token) {
    std::vector<std::string> h;
    h.push_back("Content-Type: " + content_type);
    h.push_back("If-None-Match: *");
    h.push_back("x-amz-content-sha256: " + digest);
    h.push_back("x-amz-meta-sha256: " + digest);
    if (!token.empty()) h.push_back("x-amz-security-token: " + token);
    return h;
}

json::Value watch_delivery_checkpoint(const json::Value& row) {
    const auto* watch = row.find("watch");
    const auto id = row.str("item_id");
    if (!watch || id.empty() || watch->str("watch_id").empty() || watch->str("content_sha256").empty()) return {};
    auto value = json::Value::object();
    value.set("watch", watch->str("watch_id"));
    value.set("key", id);
    value.set("version", row.integer("version"));
    value.set("url", row.str("url"));
    value.set("content_sha256", watch->str("content_sha256"));
    return value;
}

json::Value forum_delivery_checkpoint(const json::Value& row) {
    const auto* conversation = row.find("conversation");
    if (!conversation || conversation->str("conversation_id") != row.str("item_id")) return {};
    return watch_delivery_checkpoint(row);
}

json::Value official_watch_delivery_checkpoint(const json::Value& row) {
    if (row.has("media_refs") || row.has("conversation")) return {};
    auto checkpoint = watch_delivery_checkpoint(row);
    if (checkpoint.is_null()) return {};
    checkpoint.set("spec_sha256", row.find("watch")->str("spec_sha256"));
    checkpoint.set("incumbent_sha256", content_digest(row.str("title"), row.str("published_at"), row.str("text")));
    return checkpoint;
}

}  // namespace

std::vector<std::string> s3_put_headers(const std::string& payload, const std::string& content_type, const std::string& token) {
    return put_headers(sha256_hex(payload), content_type, token);
}

// ── stores ──

bool ObjectStore::put_new_file(const std::string&, std::FILE*, uint64_t, const std::string&, const std::string&) {
    throw SinkRefused("store_failed", "destination does not accept streamed objects");
}

std::string ObjectStore::read_sha256(const std::string&, uint64_t) {
    throw SinkRefused("readback_failed", "destination does not verify streamed objects");
}

DirectoryStore::DirectoryStore(std::string root) : root_(std::move(root)) { make_dirs(root_, 0700); }

std::string DirectoryStore::output_path(const std::string& key) {
    if (key.find("..") != std::string::npos || starts_with(key, "/")) throw SinkRefused("invalid_name", "key escapes the store");
    std::string path = root_ + "/" + key;
    make_dirs(path.substr(0, path.rfind('/')), 0700);
    return path;
}

bool DirectoryStore::put_new(const std::string& key, const std::string& payload, const std::string&) {
    return create_exclusive(output_path(key), payload);
}

void DirectoryStore::stage_original(DurableLinks& group, const std::string& key, const std::string& bytes) {
    group.stage(output_path(key), [&] { return gzip_deterministic(bytes); });
}

bool DirectoryStore::put_new_file(const std::string& key, std::FILE* data, uint64_t bytes,
                                  const std::string&, const std::string&) {
    return create_exclusive(output_path(key), data, bytes);
}

std::string DirectoryStore::read_sha256(const std::string& key, uint64_t bytes) {
    if (key.find("..") != std::string::npos || starts_with(key, "/")) throw SinkRefused("invalid_name", "key escapes the store");
    File file(std::fopen((root_ + "/" + key).c_str(), "rb"), std::fclose);
    if (!file) throw SinkRefused("readback_failed", "cannot open stored object");
    return sha256_file(file.get(), bytes);
}

std::string DirectoryStore::read(const std::string& key) { return read_file(root_ + "/" + key); }

namespace {

void read_credentials_file(const std::string& path, const std::string& profile, std::string& access, std::string& secret,
                           std::string& token) {
    std::ifstream in(path);
    std::string line, section;
    while (std::getline(in, line)) {
        line = py_strip(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = py_strip(line.substr(1, line.size() - 2));
            continue;
        }
        if (section != profile) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = py_strip(line.substr(0, eq)), v = py_strip(line.substr(eq + 1));
        if (k == "aws_access_key_id") access = v;
        else if (k == "aws_secret_access_key") secret = v;
        else if (k == "aws_session_token") token = v;
    }
}

size_t append_body(char* d, size_t s, size_t n, void* u) {
    static_cast<std::string*>(u)->append(d, s * n);
    return s * n;
}

size_t discard_body(char*, size_t s, size_t n, void*) { return s * n; }

struct DigestBody {
    Sha256 sha;
    uint64_t remaining;
};

size_t digest_body(char* data, size_t size, size_t count, void* user) {
    auto& body = *static_cast<DigestBody*>(user);
    const auto len = size * count;
    if (len > body.remaining || !body.sha.update(std::string_view(data, len))) return 0;
    body.remaining -= len;
    return len;
}

std::string encode_key(const std::string& key) {
    std::string out;
    for (unsigned char c : key) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') out += static_cast<char>(c);
        else {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

}  // namespace

S3Store::S3Store(std::string bucket, std::string region, std::string endpoint)
    : bucket_(std::move(bucket)), region_(std::move(region)), endpoint_(std::move(endpoint)) {
    access_ = env("AWS_ACCESS_KEY_ID");
    secret_ = env("AWS_SECRET_ACCESS_KEY");
    token_ = env("AWS_SESSION_TOKEN");
    if (access_.empty()) {
        std::string file = env("AWS_SHARED_CREDENTIALS_FILE");
        if (file.empty()) file = env("HOME") + "/.aws/credentials";
        std::string profile = env("AWS_PROFILE");
        read_credentials_file(file, profile.empty() ? "default" : profile, access_, secret_, token_);
    }
    if (region_.empty()) region_ = env("AWS_DEFAULT_REGION");
    if (region_.empty()) region_ = env("AWS_REGION");
    if (access_.empty() || secret_.empty())
        throw SinkRefused("no_credentials", "no object-store credentials in the environment or the shared credentials file");
    if (region_.empty()) throw SinkRefused("no_region", "the object store's region is not set");
}

std::string S3Store::identity() const {
    return sha256_hex(json::dump(json::Array{bucket_, region_, endpoint_}));
}

std::string S3Store::object_url(const std::string& key) const {
    if (!endpoint_.empty()) return endpoint_ + "/" + bucket_ + "/" + encode_key(key);  // path style (a local endpoint)
    return "https://" + bucket_ + ".s3." + region_ + ".amazonaws.com/" + encode_key(key);
}

bool S3Store::put_new(const std::string& key, const std::string& payload, const std::string& content_type) {
    return put(key, sha256_hex(payload), content_type, payload.size(), payload.data(), nullptr);
}

bool S3Store::put_new_file(const std::string& key, std::FILE* data, uint64_t bytes, const std::string& digest,
                          const std::string& content_type) {
    seek_file(data);
    return put(key, digest, content_type, bytes, nullptr, data);
}

namespace {
CURLcode perform_transfer(CURL* handle, const std::function<bool()>& interrupted) {
    if (interrupted) {
        const auto progress = +[](void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept -> int {
            try {
                return (*static_cast<const std::function<bool()>*>(context))();
            } catch (...) {
                return 1;
            }
        };
        curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, progress);
        curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &interrupted);
        curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
    }
    return curl_easy_perform(handle);
}
}  // namespace

bool S3Store::put(const std::string& key, const std::string& digest, const std::string& content_type,
                  uint64_t bytes, const char* payload, std::FILE* file) {
    CURL* h = curl_easy_init();
    if (!h) throw SinkRefused("store_failed", "cannot initialize S3 transfer");
    struct curl_slist* headers = nullptr;
    for (const auto& header : put_headers(digest, content_type, token_)) headers = curl_slist_append(headers, header.c_str());
    std::string sigv4 = "aws:amz:" + region_ + ":s3";
    std::string userpwd = access_ + ":" + secret_;
    curl_easy_setopt(h, CURLOPT_URL, object_url(key).c_str());
    if (file) {
        curl_easy_setopt(h, CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(h, CURLOPT_READDATA, file);
        curl_easy_setopt(h, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(bytes));
    } else {
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, "PUT");
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, payload);
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(bytes));
    }
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(h, CURLOPT_AWS_SIGV4, sigv4.c_str());
    curl_easy_setopt(h, CURLOPT_USERPWD, userpwd.c_str());
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, discard_body);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    CURLcode rc = perform_transfer(h, interrupted_);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(h);
    if (rc == CURLE_ABORTED_BY_CALLBACK) throw SinkRefused("transfer_interrupted", "interrupted during transfer");
    if (rc != CURLE_OK) throw SinkRefused("store_failed", std::string("PUT: ") + curl_easy_strerror(rc));
    if (status == 412 || status == 409) return false;  // exists: the same digest is the same bytes
    if (status < 200 || status >= 300) throw SinkRefused("store_failed", "PUT answered HTTP " + std::to_string(status));
    return true;
}

std::string S3Store::read(const std::string& key) {
    std::string body;
    read_into(key, append_body, &body);
    return body;
}

std::string S3Store::read_bounded(const std::string& key, uint64_t max_bytes) {
    struct Buffer {
        std::string bytes;
        uint64_t limit;
    } buffer{{}, max_bytes};
    read_into(key, [](char* data, size_t size, size_t count, void* target) -> size_t {
        auto& b = *static_cast<Buffer*>(target);
        if (size && count > (b.limit - b.bytes.size()) / size) return 0;
        try {
            b.bytes.append(data, size * count);
        } catch (...) {
            return 0;
        }
        return size * count;
    }, &buffer);
    return std::move(buffer.bytes);
}

std::string S3Store::read_sha256(const std::string& key, uint64_t bytes) {
    DigestBody body{Sha256(), bytes};
    read_into(key, digest_body, &body);
    if (body.remaining) throw SinkRefused("readback_failed", "stored object length differs");
    return body.sha.finish();
}

std::optional<std::string> S3Store::probe_sha256(const std::string& key, uint64_t bytes) {
    DigestBody body{Sha256(), bytes};
    if (!read_into(key, digest_body, &body, true)) return std::nullopt;
    if (body.remaining) throw SinkRefused("object_length", "stored object length differs");
    return body.sha.finish();
}

bool S3Store::read_into(const std::string& key, size_t (*write)(char*, size_t, size_t, void*), void* data,
                        bool allow_missing) {
    CURL* h = curl_easy_init();
    if (!h) throw SinkRefused("readback_failed", "cannot initialize S3 transfer");
    std::string sigv4 = "aws:amz:" + region_ + ":s3";
    std::string userpwd = access_ + ":" + secret_;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("x-amz-content-sha256: " + sha256_hex("")).c_str());
    if (!token_.empty()) headers = curl_slist_append(headers, ("x-amz-security-token: " + token_).c_str());
    curl_easy_setopt(h, CURLOPT_URL, object_url(key).c_str());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(h, CURLOPT_AWS_SIGV4, sigv4.c_str());
    curl_easy_setopt(h, CURLOPT_USERPWD, userpwd.c_str());
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, data);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    CURLcode rc = perform_transfer(h, interrupted_);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(h);
    if (rc == CURLE_ABORTED_BY_CALLBACK) throw SinkRefused("transfer_interrupted", "interrupted during transfer");
    // A bounded digest callback may stop before consuming an error response.
    if (status == 404 && allow_missing) return false;
    if (status == 200 && allow_missing && rc == CURLE_WRITE_ERROR)
        throw SinkRefused("object_length", "stored object exceeds declared length");
    if (rc != CURLE_OK) throw SinkRefused("readback_failed", std::string("GET: ") + curl_easy_strerror(rc));
    if (status != 200) throw SinkRefused("readback_failed", "GET answered HTTP " + std::to_string(status));
    return true;
}

// ── the writer ──

FeedSink::FeedSink(SinkConfig config, ObjectStore& store, State& state, const Decisions& decisions)
    : config_(std::move(config)), store_(store), state_(state), decisions_(decisions) {}

void FeedSink::check_source(const std::string& source) const {
    // The US-persons hold: a held source is never written live without the ruling named.
    if ((store_.live() || !config_.publication_pin.empty()) && std::find(person_sources().begin(), person_sources().end(), source) != person_sources().end() &&
        !person_ruling_given(config_.person_ruling))
        throw SinkRefused(outside_word("person_held"), source + " holds posts by private persons: "
                                       "no live collection until the ruling is named");
}

void FeedSink::check(const std::string& source, const json::Value& item, size_t index) const {
    std::string where = "item " + std::to_string(index);
    try {
        check_item(item);
    } catch (const ItemRefused& e) {
        throw SinkRefused(e.code(), where + ": " + e.what());
    }
    if (item.str("record_source") != source) throw SinkRefused("wrong_source", where + " is a " + item.str("record_source") + " item");
    if (has_board_origin(item) &&
        (!record_contract(source).supports_restricted_origin() || (!config_.raw_store && !(config_.board_origin_spool && !store_.live()))))
        throw SinkRefused("origin_evidence_destination", where + " requires the BBS original-evidence destination");
    const json::Value& prov = *item.find("provenance");
    if (prov.str("collector") != config_.collector)
        throw SinkRefused("wrong_collector", where + " names collector " + prov.str("collector"));
    const auto* watch = item.find("watch");
    const auto held = config_.decisions_of ? config_.decisions_of(watch ? watch->str("watch_id") : "", watch ? watch->str("run_id") : "")
                                           : nullptr;
    const Decisions& decisions = held ? *held : decisions_;
    const TermsDecision* d = decisions.find(prov.str("terms_decision_id"));
    if (!d) throw SinkRefused("terms_undecided", where + " names terms decision " + prov.str("terms_decision_id") + ", which is not recorded");
    if (!d->covers_source(source) || d->decision != "collect")
        throw SinkRefused("terms_refused", where + ": decision " + d->id + " does not let " + source + " collect");
    std::string robots = prov.str("robots");
    if (robots == "api_terms" && d->robots != "api_terms")
        throw SinkRefused("terms_refused", where + " says api_terms; decision " + d->id + " requires robots to be read");
    if (starts_with(robots, "robots_override:")) {
        bool recorded = d->robots == "owner_override" || (d->robots == "default" && decisions.robots()) ||
                        (is_recipe_override(robots) && watch && !watch->str("robots_reason").empty());
        if (!recorded) throw SinkRefused("terms_refused", where + " says it overrode robots; decision " + d->id + " records no owner override");
    }
}

bool FeedSink::admits(const json::Value& item) const {
    if (!config_.languages.empty()) {
        std::string primary = ascii_lower(split(item.str("language"), '-')[0]);
        if (std::find(config_.languages.begin(), config_.languages.end(), primary) == config_.languages.end()) return false;
    }
    if (!config_.keywords.empty()) {
        std::string words = ascii_lower(item.str("title") + "\n" + item.str("text"));
        bool any = false;
        for (const auto& k : config_.keywords) any |= words.find(ascii_lower(k)) != std::string::npos;
        if (!any) return false;
    }
    return true;
}

json::Value FeedSink::put_batch(const std::string& source, const std::vector<json::Value>& batch, const std::string& day_path) {
    std::string text;
    for (const auto& it : batch) text += item_line(it) + "\n";
    std::string payload = gzip_deterministic(text);
    std::string digest = sha256_hex(payload);
    std::string key = batch_key(config_.prefix, source, day_path, config_.collector, digest.substr(0, 24));
    store_.put_new(key, payload, "application/gzip");
    std::string held = sha256_hex(store_.read(key));
    if (held != digest)
        throw SinkRefused("readback_mismatch", key + " reads back as " + held.substr(0, 12) + "..., not the " + digest.substr(0, 12) + "... written");
    json::Value k = json::Value::object();
    k.set("key", key);
    k.set("sha256", digest);
    k.set("items", static_cast<long long>(batch.size()));
    k.set("bytes", static_cast<long long>(payload.size()));
    auto manifests = write_media_manifests(batch, store_);
    if (manifests.size()) k.set("media_manifests", std::move(manifests));
    return k;
}

std::string FeedSink::destination(bool comments) const {
    json::Array parts{store_.identity(), config_.prefix, config_.collector};
    if (comments) parts.emplace_back("youtube-comments");
    if (!config_.bluesky_watch.empty()) parts.emplace_back(bluesky_shard_counter(config_.bluesky_watch));
    if (!config_.outbox_shard.empty()) parts.emplace_back(config_.outbox_shard);
    return sha256_hex(json::dump(parts));
}

std::string FeedSink::quota_counter(bool comments) const {
    if (!config_.bluesky_watch.empty()) return bluesky_shard_counter(config_.bluesky_watch);
    const auto& base = config_.quota_scope.empty() ? config_.collector : config_.quota_scope;
    return comments ? base + kYoutubeCommentQuotaSuffix : base;
}

void FeedSink::stage(const std::string& source, const json::Value& first, const json::Array& rest, const RawBody& raw) {
    check_source(source);
    // A group may contain thousands of rows from one original. Serialize
    // selected items directly instead of copying their complete JSON trees.
    struct Batch {
        std::string payload;
        size_t count = 0;
        bool protected_origin = false;
    } items, comments;
    const bool split = source == "youtube" && config_.youtube_comment_daily_cap.has_value();
    auto add = [&](const json::Value& item) {
        check(source, item, items.count + comments.count);
        if (!admits(item)) return;
        auto& batch = split && item.str("collected_via") == "comments" ? comments : items;
        if (config_.board_origin_spool && !config_.raw_store && has_board_origin(item)) {
            if (raw.sha256.empty() || original_digest(item) != raw.sha256)
                throw SinkRefused("origin_evidence_original", "protected BBS evidence requires its fetched original");
            batch.protected_origin = true;
        }
        batch.payload += batch.count ? ',' : '[';
        batch.payload += json::dump(item);
        ++batch.count;
    };
    add(first);
    for (const auto& item : rest) add(item);
    auto stage = [&](Batch& batch, bool comment_queue) {
        if (!batch.count) return;
        batch.payload += ']';
        const bool keep = config_.raw_store || batch.protected_origin;
        static const std::string empty;
        state_.stage_delivery(destination(comment_queue), source, batch.payload, static_cast<long long>(batch.count),
                              keep ? raw.sha256 : empty, keep ? raw.content_type : empty, keep ? raw.body : empty,
                              config_.mission_evidence, config_.publication_pin);
    };
    stage(items, false);
    stage(comments, true);
}

bool FeedSink::pending(const std::string& source) {
    return state_.has_pending_delivery(destination(), source) ||
           (source == "youtube" && config_.youtube_comment_daily_cap &&
            state_.has_pending_delivery(destination(true), source));
}

int FeedSink::youtube_comment_room(double now) const {
    if (!config_.youtube_comment_daily_cap) return config_.daily_cap;
    return queue_room("youtube", *config_.youtube_comment_daily_cap, now, true);
}

int FeedSink::delivery_room(const std::string& source, double now) const {
    return queue_room(source, config_.daily_cap, now, false);
}

int FeedSink::queue_room(const std::string& source, int cap, double now, bool comments) const {
    const auto remaining = static_cast<long long>(cap) - state_.written_on(source, quota_counter(comments), utc_day(now)) -
        state_.pending_delivery_items(destination(comments), source);
    return static_cast<int>(std::max(0LL, remaining));
}

json::Value FeedSink::drain_one(const std::string& source, double now, const json::Value* acquisition) {
    const bool split = source == "youtube" && config_.youtube_comment_daily_cap.has_value();
    if (split && !upgraded_youtube_outbox_) {
        state_.move_unreserved_youtube_comments(destination(), destination(true));
        upgraded_youtube_outbox_ = true;
    }
    auto primary = drain_queue(source, now, false, acquisition);
    if (!primary.is_null() || !split) return primary;
    return drain_queue(source, now, true, acquisition);
}

static std::pair<std::string, std::string> delivery_run(const json::Value& item) {
    const auto* watch = item.find("watch");
    return watch ? std::pair{watch->str("watch_id"), watch->str("run_id")} : std::pair<std::string, std::string>{};
}

static bool active_standing_delivery_run(State& state, const std::string& run) {
    const auto separator = run.rfind('-');
    if (separator == std::string::npos) return false;
    const auto saved = state.control_get("collections", run.substr(0, separator));
    if (!saved) return false;
    const auto collection = json::parse(*saved);
    return collection.str("mode") == "standing" && collection.str("active_run") == run.substr(separator + 1);
}

json::Value FeedSink::drain_queue(const std::string& source, double now, bool comments, const json::Value* acquisition) {
    auto pending = state_.pending_deliveries(destination(comments), source, config_.batch_max_items);
    if (pending.empty()) return {};
    const bool retry = pending.front().count > 0;
    const double attempt_at = retry ? pending.front().attempt_at : now;
    const auto day = utc_day(attempt_at);
    const int cap = comments ? *config_.youtube_comment_daily_cap : config_.daily_cap;
    const auto& pin = pending.front().publication_pin;
    const bool shared_queue = config_.shared_standing_queue || !pin.empty();
    int room = retry ? 0 : std::min(config_.batch_max_items,
        std::max(0, cap - state_.written_on(source, quota_counter(comments), day)));
    std::vector<json::Value> batch;
    std::vector<int> totals;
    std::pair<std::string, std::string> batch_run;
    for (auto& next : pending) {
        if ((retry && (!next.count || next.attempt_at != attempt_at)) || (!retry && !room)) break;
        if (next.publication_pin != pin) break;
        auto decoded = json::parse(next.items);
        std::string{}.swap(next.items);
        auto& items = decoded.as_array();
        // A staged response can span batches. Keep the whole protected response on its admitted route.
        if (record_contract(source).supports_restricted_origin() && !next.raw_sha.empty() && !config_.raw_store && !config_.board_origin_spool &&
            std::any_of(items.begin(), items.end(), has_board_origin))
            throw SinkRefused("origin_evidence_destination", "the pending BBS response requires protected output");
        const int total = static_cast<int>(items.size());
        if (shared_queue && !retry) {
            // Reserve only the contiguous queue prefix from this run. A previous
            // binary can still retry the exact reservation in queue order.
            const auto owner = delivery_run(items.at(next.offset));
            if (totals.empty()) batch_run = owner;
            else if (owner != batch_run) break;
        }
        if (!retry) {
            next.count = std::min(room, total - next.offset);
            next.attempt_at = attempt_at;
            room -= next.count;
        }
        auto begin = items.begin() + next.offset;
        batch.insert(batch.end(), std::make_move_iterator(begin), std::make_move_iterator(begin + next.count));
        totals.push_back(total);
    }
    if (batch.empty()) return {};
    if (shared_queue) {
        // Older reservations can already contain multiple runs. Retry them as
        // written and keep the drainer's receipt when there is no common owner.
        batch_run = delivery_run(batch.front());
        if (!std::all_of(batch.begin(), batch.end(), [&](const auto& item) { return delivery_run(item) == batch_run; }))
            batch_run = {};
        batch_owner_ = batch_run;
    }
    pending.resize(totals.size());
    if (!retry) {
        // The first final reservation also records that the reader is finished.
        // Mid-run spool drains never advance this recovery boundary.
        const auto summary = acquisition ? ops::seal_acquisition(*acquisition) : std::string{};
        state_.grouped_write([&] {
            for (size_t i = 0; i < totals.size(); ++i)
                state_.prepare_delivery(pending[i].id, pending[i].count, attempt_at);
            if (acquisition) state_.control_set(ops::acquisition_kind, config_.standing_run_id, summary);
        });
    }
    const int sent = static_cast<int>(batch.size());
    // Multiple routes can stage the same occurrence and version. Settle those
    // reservations together, while counting and checkpointing the emitted row once.
    std::set<std::pair<std::string, long long>> seen;
    std::erase_if(batch, [&](const auto& item) { return !seen.insert(delivery_identity(item)).second; });
    const int duplicates = sent - static_cast<int>(batch.size());
    int legacy_comments = 0;
    json::Array checkpoints;
    std::map<std::string, int> publisher_comments;
    const bool bluesky = source == "bluesky" && !config_.bluesky_watch.empty();
    const bool telegram = source == "telegram" && config_.quota_scope.empty();
    const bool publisher = (source == "official_media" || source == "web_news") && config_.quota_scope.empty();
    const bool naver = source == "naver" && config_.quota_scope.empty();
    const bool alert = source == "first_alert" && starts_with(config_.quota_scope, "first_alert:");
    const bool forum = (source == compat::records::forum || record_contract(source).pages == PageContract::board) && config_.quota_scope.empty();
    const bool official_watch = (source == "calendar" || source == "outlet_fetch" || official_source(source)) && config_.quota_scope.empty();
    if (bluesky || telegram || publisher || naver || alert || forum || official_watch ||
        (source == "youtube" && config_.quota_scope.empty())) {
        for (const auto& row : batch) {
            if (publisher) {
                const auto* watch = row.find("watch");
                if (watch && publisher_comment_method(watch->str("extraction")) && row.str("collected_via") == "comments")
                    ++publisher_comments[watch->str("watch_id")];
            }
            auto checkpoint = bluesky ? bluesky_delivery_checkpoint(row) :
                telegram ? telegram_delivery_checkpoint(row) :
                publisher ? publisher_delivery_checkpoint(row) :
                naver ? naver_delivery_checkpoint(row, day) :
                alert ? first_alert_delivery_checkpoint(row) :
                forum ? forum_delivery_checkpoint(row) :
                official_watch ? official_watch_delivery_checkpoint(row) : youtube_delivery_checkpoint(row);
            if (!checkpoint.is_null()) checkpoints.push_back(std::move(checkpoint));
        }
    }
    if (!comments && source == "youtube" && config_.youtube_comment_daily_cap)
        legacy_comments = static_cast<int>(std::count_if(batch.begin(), batch.end(), [](const json::Value& item) {
            return item.str("collected_via") == "comments";
        }));
    std::optional<publication::Manifest> grant;
    try {
        grant = publication::pinned(config_.publication, pin, source, batch.front(), config_.mission_evidence);
        if (grant && std::find(person_sources().begin(), person_sources().end(), source) != person_sources().end())
            publication::require(person_ruling_given(config_.person_ruling), "person_held");
        if (config_.publication) config_.publication->check_storage();
    } catch (const publication::Refusal& e) {
        throw SinkRefused(e.what(), "the queued publication grant must be restored");
    }
    auto receipt = write_batch(source, std::move(batch), {}, attempt_at, pending, comments);
    if (grant) {
        const auto& keys = receipt.find("keys")->as_array();
        if (keys.size() != 1) throw SinkRefused("publication_batch", "expected one reserved batch");
        try {
            publication::inventory(*grant, keys.front(), config_.publication->local(*grant));
        } catch (const publication::Refusal& e) {
            throw SinkRefused(e.what(), "the local publication inventory could not be verified");
        }
    }
    const int written = static_cast<int>(receipt.integer("written"));
    if (written + duplicates != sent)
        throw SinkRefused("outbox_validation_changed", "pending batch no longer validates");
    receipt.set("duplicates", duplicates);
    if (!config_.receipt_site_id.empty()) receipt.set("site_id", config_.receipt_site_id);
    state_.grouped_write([&] {
        if (grant) {
            try {
                auto id = publication::Ledger(state_).enqueue(std::move(*grant), *config_.publication);
                receipt.set("publication_id", id);
            } catch (const publication::Refusal& e) {
                throw SinkRefused(e.what(), "external publication is pending");
            }
        }
        for (size_t i = 0; i < totals.size(); ++i) state_.settle_delivery(pending[i], totals[i]);
        if (!config_.standing_run_id.empty()) {
            // SQLite can reuse an outbox row ID after the queue empties.
            const auto key = std::to_string(attempt_at) + ":" + sha256_hex(json::dump(*receipt.find("keys")));
            const auto& owner = active_standing_delivery_run(state_, batch_run.second) ? batch_run.second : config_.standing_run_id;
            state_.control_set(standing_delivery_receipts(owner), key, json::dump(receipt));
        }
        state_.add_written(source, quota_counter(comments), day, written - legacy_comments);
        if (legacy_comments) state_.add_written(source, quota_counter(true), day, legacy_comments);
        std::map<std::string, int> watch_counts;
        for (const auto& checkpoint : checkpoints) {
            const auto watch = bluesky ? config_.bluesky_watch : checkpoint.str("watch");
            const auto kind = source + "_delivery:" + watch;
            const auto key = checkpoint.str("key");
            const auto previous = state_.control_get(kind, key);
            if (!previous || json::parse(*previous).integer("version") < checkpoint.integer("version"))
                state_.control_set(kind, key, json::dump(checkpoint));
            if (telegram || publisher || naver || alert) ++watch_counts[watch];
        }
        for (const auto& [watch, count] : watch_counts) {
            const auto counter = publisher ? publisher_delivery_counter(watch) :
                naver ? naver_delivery_counter(watch) : alert ? "first_alert_delivery:" + watch : telegram_delivery_counter(watch);
            state_.add_written(source, counter, day, count);
        }
        for (const auto& [watch, count] : publisher_comments)
            state_.add_written(source, publisher_comment_delivery_counter(watch), day, count);
    });
    if (!comments && retry) upgraded_youtube_outbox_ = false;
    return receipt;
}

json::Value FeedSink::write(const std::string& source, std::vector<json::Value> items, const std::vector<RawBody>& raw, double now) {
    return write_batch(source, std::move(items), raw, now);
}

json::Value FeedSink::write_batch(const std::string& source, std::vector<json::Value> items,
                                 const std::vector<RawBody>& raw, double now,
                                 const std::vector<PendingDelivery>& pending, bool comments) {
    check_source(source);
    const bool outbox = !pending.empty();
    // Keep the interval between writing a raw object and linking its item
    // batch indivisible to local retirement, including local-only writers.
    Descriptor spool;
    auto* directory = dynamic_cast<DirectoryStore*>(&store_);
    if (directory) {
        const auto path = directory->describe().substr(4);
        if (!::access((path + "/.ghimera-producer").c_str(), F_OK) || errno != ENOENT) {
            spool.reset(::open(path.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_RDONLY));
            if (!spool || ::flock(spool.get(), LOCK_SH | LOCK_NB))
                throw SinkRefused("publication_busy", "local evidence is being retired");
        }
    }
    for (size_t i = 0; i < items.size(); ++i) check(source, items[i], i);
    std::string day = utc_day(now);
    std::string day_path = replace_all(day, "-", "/");
    const bool restricted_only = config_.board_origin_spool && !config_.raw_store;
    std::set<std::string> restricted_digests;
    if (restricted_only) {
        for (const auto& item : items)
            if (has_board_origin(item) && (outbox || admits(item))) restricted_digests.insert(original_digest(item));
        if (restricted_digests.contains(""))
            throw SinkRefused("origin_evidence_original", "protected BBS evidence requires its fetched original");
    }
    // raw bytes first, so an item never names a raw object that is not there
    std::map<std::string, std::string> raw_keys;
    DurableLinks originals;
    auto needs_original = [&](const std::string& sha) {
        return (!restricted_only || restricted_digests.contains(sha)) && !raw_keys.contains(sha);
    };
    auto store_original = [&](const std::string& sha, const std::string& type, const std::string& bytes) {
        const std::string ext = type == "text/html" ? "html" : type == "application/pdf" ? "pdf" : "bin";
        const std::string key = config_.prefix + "raw/" + source + "/" + day_path + "/" + sha + "." + ext + ".gz";
        if (directory) directory->stage_original(originals, key, bytes);
        else store_.put_new(key, gzip_deterministic(bytes), "application/gzip");
        if (sha256_hex(gunzip(store_.read(key))) != sha)
            throw SinkRefused("readback_mismatch", key + " does not read back as the bytes fetched");
        raw_keys.emplace(sha, key);
    };
    if (config_.raw_store || outbox || restricted_only) {
        for (const auto& r : raw)
            if (needs_original(r.sha256)) store_original(r.sha256, r.content_type, r.body);
        for (const auto& delivery : pending)
            if (!delivery.raw_sha.empty() && needs_original(delivery.raw_sha))
                store_original(delivery.raw_sha, delivery.raw_type, state_.delivery_raw_body(delivery));
    }
    originals.seal();
    if (restricted_only && raw_keys.size() != restricted_digests.size())
        throw SinkRefused("origin_evidence_original", "protected BBS evidence requires its fetched original");
    for (auto& it : items) {
        if (restricted_only && !has_board_origin(it)) continue;
        json::Value* pr = it.find("provider_record");
        json::Value* rawb = pr ? pr->find("raw") : nullptr;
        if (rawb) {
            auto k = raw_keys.find(rawb->str("sha256"));
            if (k != raw_keys.end()) rawb->set("key", k->second);
        }
    }
    // indices, never copies: a site can hand over tens of thousands of post items
    std::vector<size_t> unique;
    size_t not_selected = 0, duplicates = 0;
    std::set<std::pair<std::string, long long>> seen;
    for (size_t i = 0; i < items.size(); ++i) {
        if (!outbox && !admits(items[i])) { ++not_selected; continue; }
        if (outbox || seen.insert(delivery_identity(items[i])).second) unique.push_back(i);
        else ++duplicates;
    }
    const int cap = comments ? *config_.youtube_comment_daily_cap : config_.daily_cap;
    int used = state_.written_on(source, quota_counter(comments), day);
    int room = std::max(0, cap - used);
    size_t keep = outbox ? unique.size() : std::min<size_t>(static_cast<size_t>(room), unique.size());
    json::Value keys = json::Value::array();
    auto verified = json::Value::array();
    std::set<std::string> evidence_origins;
    const size_t chunk = outbox ? keep : static_cast<size_t>(config_.batch_max_items);
    for (size_t start = 0; start < keep; start += chunk) {
        size_t end = std::min(keep, start + chunk);
        std::vector<json::Value> batch;
        batch.reserve(end - start);
        for (size_t k = start; k < end; ++k) batch.push_back(std::move(items[unique[k]]));
        keys.push(put_batch(source, batch, day_path));
        for (const auto& item : batch) {
            if (verified.size() >= 256) break;
            if (const auto* watch = item.find("watch")) {
                const auto proof = record_proof(sha256_hex(item.str("item_id")), item.integer("version"),
                                                watch->str("body_sha256"));
                verified.push(json::Array{proof, keys.as_array().back().str("sha256")});
            }
        }
        if (config_.mission_evidence) {
            for (const auto& item : batch) {
                const auto origin = public_http_origin(item.str("url"));
                if (!origin.empty()) evidence_origins.insert(origin);
                if (const auto* watch = item.find("watch")) {
                    const auto final_origin = public_http_origin(watch->str("final_url"));
                    if (!final_origin.empty()) evidence_origins.insert(final_origin);
                }
            }
        }
    }
    if (!outbox) state_.add_written(source, quota_counter(), day, static_cast<int>(keep));
    // Items over today's cap are never silently lost: they are spilled beside the state, by day,
    // and the receipt counts them (the watch has already marked them seen).
    size_t spilled = 0;
    if (keep < unique.size() && !config_.state_dir.empty()) {
        std::string folder = config_.state_dir + "/spill/" + source;
        make_dirs(folder, 0700);
        std::ofstream out(folder + "/" + day + ".jsonl", std::ios::app);
        for (size_t k = keep; k < unique.size(); ++k) {
            out << item_line(items[unique[k]]) << "\n";
            ++spilled;
        }
    }
    json::Value receipt = json::Value::object();
    receipt.set("schema", "ghimera.feed-batch/1");
    receipt.set("source", source);
    receipt.set("collector", config_.collector);
    receipt.set("store", store_.describe());
    receipt.set("day", day);
    receipt.set("keys", keys);
    if (verified.size()) receipt.set("verified_records", std::move(verified));
    if (config_.mission_evidence) receipt.set("evidence_origins", json::Array(evidence_origins.begin(), evidence_origins.end()));
    receipt.set("items_in", static_cast<long long>(items.size()));
    receipt.set("written", static_cast<long long>(keep));
    receipt.set("not_selected", static_cast<long long>(not_selected));
    receipt.set("duplicates", static_cast<long long>(duplicates));
    receipt.set("capped", static_cast<long long>(unique.size() - keep));
    receipt.set("written_today", used + static_cast<int>(keep));
    receipt.set("daily_cap", cap);
    if (comments) receipt.set("stream", "youtube_comments");
    receipt.set("spilled", static_cast<long long>(spilled));
    receipt.set("raw_objects", static_cast<long long>(raw_keys.size()));
    receipt.set("at", utc_iso(now));
    if (!config_.state_dir.empty()) {
        std::string folder = config_.state_dir + "/receipts/" + source + "/" + config_.collector;
        make_dirs(folder, 0700);
        std::ofstream out(folder + "/" + day + ".jsonl", std::ios::app);
        json::DumpOptions o;
        o.sort_keys = true;
        out << json::dump(receipt, o) << "\n";
    }
    return receipt;
}

}  // namespace ghn
