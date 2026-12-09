#include "sink.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <fstream>
#include <set>

#include "item.hpp"
#include "rx.hpp"
#include "util.hpp"

namespace ghn {

std::string batch_key(const std::string& prefix, const std::string& source, const std::string& day_path,
                      const std::string& collector, const std::string& batch) {
    static const Regex name("\\A[A-Za-z0-9][A-Za-z0-9_-]{0,63}\\z");
    if (!name.search(collector) || !name.search(batch)) throw SinkRefused("invalid_name", "collector and batch are [A-Za-z0-9_-]");
    if (!prefix.empty() && prefix.back() != '/') throw SinkRefused("invalid_name", "prefix is empty or ends in '/'");
    return prefix + source + "/" + day_path + "/" + collector + "." + batch + ".items.jsonl.gz";
}

std::vector<std::string> s3_put_headers(const std::string& payload, const std::string& content_type, const std::string& token) {
    std::vector<std::string> h;
    h.push_back("Content-Type: " + content_type);
    h.push_back("If-None-Match: *");
    h.push_back("x-amz-content-sha256: " + sha256_hex(payload));
    h.push_back("x-amz-meta-sha256: " + sha256_hex(payload));
    if (!token.empty()) h.push_back("x-amz-security-token: " + token);
    return h;
}

// ── stores ──

DirectoryStore::DirectoryStore(std::string root) : root_(std::move(root)) { make_dirs(root_, 0700); }

bool DirectoryStore::put_new(const std::string& key, const std::string& payload, const std::string&) {
    if (key.find("..") != std::string::npos || starts_with(key, "/")) throw SinkRefused("invalid_name", "key escapes the store");
    std::string path = root_ + "/" + key;
    make_dirs(path.substr(0, path.rfind('/')), 0700);
    return create_exclusive(path, payload, 0600);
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

std::string S3Store::object_url(const std::string& key) const {
    if (!endpoint_.empty()) return endpoint_ + "/" + bucket_ + "/" + encode_key(key);  // path style (a local endpoint)
    return "https://" + bucket_ + ".s3." + region_ + ".amazonaws.com/" + encode_key(key);
}

bool S3Store::put_new(const std::string& key, const std::string& payload, const std::string& content_type) {
    CURL* h = curl_easy_init();
    std::string response;
    struct curl_slist* headers = nullptr;
    for (const auto& h : s3_put_headers(payload, content_type, token_)) headers = curl_slist_append(headers, h.c_str());
    std::string sigv4 = "aws:amz:" + region_ + ":s3";
    std::string userpwd = access_ + ":" + secret_;
    curl_easy_setopt(h, CURLOPT_URL, object_url(key).c_str());
    curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, payload.data());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(h, CURLOPT_AWS_SIGV4, sigv4.c_str());
    curl_easy_setopt(h, CURLOPT_USERPWD, userpwd.c_str());
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, append_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    CURLcode rc = curl_easy_perform(h);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(h);
    if (rc != CURLE_OK) throw SinkRefused("store_failed", std::string("PUT: ") + curl_easy_strerror(rc));
    if (status == 412 || status == 409) return false;  // exists: the same digest is the same bytes
    if (status < 200 || status >= 300) throw SinkRefused("store_failed", "PUT answered HTTP " + std::to_string(status));
    return true;
}

std::string S3Store::read(const std::string& key) {
    CURL* h = curl_easy_init();
    std::string body;
    std::string sigv4 = "aws:amz:" + region_ + ":s3";
    std::string userpwd = access_ + ":" + secret_;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("x-amz-content-sha256: " + sha256_hex("")).c_str());
    if (!token_.empty()) headers = curl_slist_append(headers, ("x-amz-security-token: " + token_).c_str());
    curl_easy_setopt(h, CURLOPT_URL, object_url(key).c_str());
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(h, CURLOPT_AWS_SIGV4, sigv4.c_str());
    curl_easy_setopt(h, CURLOPT_USERPWD, userpwd.c_str());
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, append_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    CURLcode rc = curl_easy_perform(h);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(h);
    if (rc != CURLE_OK) throw SinkRefused("readback_failed", std::string("GET: ") + curl_easy_strerror(rc));
    if (status != 200) throw SinkRefused("readback_failed", "GET answered HTTP " + std::to_string(status));
    return body;
}

// ── the writer ──

FeedSink::FeedSink(SinkConfig config, ObjectStore& store, State& state, const Decisions& decisions)
    : config_(std::move(config)), store_(store), state_(state), decisions_(decisions) {}

void FeedSink::check(const std::string& source, const json::Value& item, size_t index) const {
    std::string where = "item " + std::to_string(index);
    try {
        check_item(item);
    } catch (const ItemRefused& e) {
        throw SinkRefused(e.code(), where + ": " + e.what());
    }
    if (item.str("record_source") != source) throw SinkRefused("wrong_source", where + " is a " + item.str("record_source") + " item");
    const json::Value& prov = *item.find("provenance");
    if (prov.str("collector") != config_.collector)
        throw SinkRefused("wrong_collector", where + " names collector " + prov.str("collector"));
    const TermsDecision* d = decisions_.find(prov.str("terms_decision_id"));
    if (!d) throw SinkRefused("terms_undecided", where + " names terms decision " + prov.str("terms_decision_id") + ", which is not recorded");
    if (!d->covers_source(source) || d->decision != "collect")
        throw SinkRefused("terms_refused", where + ": decision " + d->id + " does not let " + source + " collect");
    std::string robots = prov.str("robots");
    if (robots == "api_terms" && d->robots != "api_terms")
        throw SinkRefused("terms_refused", where + " says api_terms; decision " + d->id + " requires robots to be read");
    if (starts_with(robots, "robots_override:")) {
        bool recorded = d->robots == "owner_override" || (d->robots == "default" && decisions_.robots());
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
    return k;
}

json::Value FeedSink::write(const std::string& source, std::vector<json::Value> items, const std::vector<RawBody>& raw, double now) {
    // The US-persons hold: a held source is never written live without the ruling named.
    if (store_.live() && std::find(uspi_held_sources().begin(), uspi_held_sources().end(), source) != uspi_held_sources().end() &&
        config_.uspi_ruling.find("d-uspi-90-day-hash") == std::string::npos &&
        config_.uspi_ruling.find("d-social-uspi-posture") == std::string::npos)
        throw SinkRefused("uspi_held", source + " is held by the owner's US-persons posture (d-uspi-90-day-hash): "
                                       "no live collection until the ruling is named");
    std::string day = utc_day(now);
    std::string day_path = replace_all(day, "-", "/");
    // raw bytes first, so an item never names a raw object that is not there
    std::map<std::string, std::string> raw_keys;
    if (config_.raw_store) {
        for (const auto& r : raw) {
            if (raw_keys.count(r.sha256)) continue;
            std::string ext = r.content_type == "text/html" ? "html" : r.content_type == "application/pdf" ? "pdf" : "bin";
            std::string key = config_.prefix + "raw/" + source + "/" + day_path + "/" + r.sha256 + "." + ext + ".gz";
            std::string gz = gzip_deterministic(r.body);
            store_.put_new(key, gz, "application/gzip");
            if (sha256_hex(gunzip(store_.read(key))) != r.sha256)
                throw SinkRefused("readback_mismatch", key + " does not read back as the bytes fetched");
            raw_keys[r.sha256] = key;
        }
    }
    for (auto& it : items) {
        json::Value* pr = it.find("provider_record");
        json::Value* rawb = pr ? pr->find("raw") : nullptr;
        if (rawb) {
            auto k = raw_keys.find(rawb->str("sha256"));
            if (k != raw_keys.end()) rawb->set("key", k->second);
        }
    }
    for (size_t i = 0; i < items.size(); ++i) check(source, items[i], i);
    // indices, never copies: a site can hand over tens of thousands of post items
    std::vector<size_t> unique;
    size_t not_selected = 0, duplicates = 0;
    std::set<std::pair<std::string, long long>> seen;
    for (size_t i = 0; i < items.size(); ++i) {
        if (!admits(items[i])) { ++not_selected; continue; }
        if (seen.insert({items[i].str("item_id"), items[i].find("version")->as_int()}).second) unique.push_back(i);
        else ++duplicates;
    }
    int used = state_.written_on(source, config_.collector, day);
    int room = std::max(0, config_.daily_cap - used);
    size_t keep = std::min<size_t>(static_cast<size_t>(room), unique.size());
    json::Value keys = json::Value::array();
    for (size_t start = 0; start < keep; start += static_cast<size_t>(config_.batch_max_items)) {
        size_t end = std::min(keep, start + static_cast<size_t>(config_.batch_max_items));
        std::vector<json::Value> batch;
        batch.reserve(end - start);
        for (size_t k = start; k < end; ++k) batch.push_back(std::move(items[unique[k]]));
        keys.push(put_batch(source, batch, day_path));
    }
    state_.add_written(source, config_.collector, day, static_cast<int>(keep));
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
    receipt.set("items_in", static_cast<long long>(items.size()));
    receipt.set("written", static_cast<long long>(keep));
    receipt.set("not_selected", static_cast<long long>(not_selected));
    receipt.set("duplicates", static_cast<long long>(duplicates));
    receipt.set("capped", static_cast<long long>(unique.size() - keep));
    receipt.set("written_today", used + static_cast<int>(keep));
    receipt.set("daily_cap", config_.daily_cap);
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
