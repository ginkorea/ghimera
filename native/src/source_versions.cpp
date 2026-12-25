#include "source_versions.hpp"

#include <algorithm>
#include <ostream>
#include <set>

#include "private_store.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "spec.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

using json::Value;

namespace {

const char* kUsage =
    "ghimera-native source-versions --config FILE [--url URL] [--save DIR]\n"
    "  Checks the whole store of kept originals and lists its versions, oldest first; FILE holds [source_refresh].\n"
    "  --save writes each original listed into the new folder DIR.\n";
constexpr auto kColumns = "SELECT sequence,id,partition,previous,captured,payload FROM versions ";

void must(bool ok, const std::string& why) { if (!ok) throw std::runtime_error("source versions: " + why); }

bool may_be_reused(const Response& response) {
    const auto names = [&](const char* header, const char* word) {
        for (const auto& part : split(ascii_lower(response.header(header)), ','))
            if (py_strip(split(part, '=')[0]) == word) return true;
        return false;
    };
    return !names("cache-control", "no-store") && !names("vary", "*");
}

Value page_of(const std::string& url, const Response& response) {
    auto headers = Value::array();
    for (const auto& [name, value] : response.headers)
        if (kept_header_names().contains(name)) headers.push(json::Array{name, utf8_sanitize(value)});
    const auto type = response.content_type();
    auto page = Value::object();
    page.set("url", url);
    page.set("final_url", url);
    page.set("status", 200);
    page.set("content_type", type.empty() ? "application/octet-stream" : type);
    page.set("body", record::pack(response.body));
    page.set("headers", std::move(headers));
    return page;
}

Value key_of(const std::string& url, const std::string& route, const std::string& asked_as) {
    auto key = Value::object();
    key.set("schema", "ghimera.source-refresh-key/1");
    key.set("url", url);
    key.set("route", route);
    key.set("representation_sha256", sha256_hex(asked_as));
    return record::read("SourceRefreshKey", key);
}

// One row, checked against its own payload.
Value decoded(Sql& row) {
    const auto payload = row.bytes(5);
    auto record = record::parse("SourceRefreshRecord", payload);
    must(record.integer("sequence") == row.number(0) && record::digest(record) == row.bytes(1) && record::digest(*record.find("key")) == row.bytes(2) &&
             (row.null(3) ? !record::given(record, "previous_sha256") : record.str("previous_sha256") == row.bytes(3)) &&
             record.find("captured_at")->as_number() == row.real_at(4),
         "version " + std::to_string(row.number(0)) + " is not as it was written");
    return record;
}

}  // namespace

std::string source_refresh_identity(Value policy) {
    policy.erase("directory");
    policy.erase("create_if_missing");
    return record::digest(policy);
}

const std::set<std::string>& kept_header_names() {
    static const std::set<std::string> kept{
        "content-type", "cache-control", "location", "etag", "last-modified", "retry-after", "content-security-policy", "content-security-policy-report-only",
        "access-control-allow-origin", "access-control-allow-methods", "access-control-allow-headers", "access-control-expose-headers", "access-control-max-age",
        "cross-origin-resource-policy", "cross-origin-opener-policy", "cross-origin-embedder-policy", "x-content-type-options", "referrer-policy", "vary"};
    return kept;
}

SourceVersions::SourceVersions(const std::string& path, std::function<double()> now)
    : SourceVersions([&] {
          const auto file = toml_to_json(read_file(path));
          const auto* table = file.find("source_refresh");
          must(table != nullptr, path + " has no [source_refresh] table");
          return *table;
      }(), std::move(now)) {}

SourceVersions::SourceVersions(const Value& table, std::function<double()> now) : now_(now ? std::move(now) : now_seconds) {
    policy_ = record::read("SourceRefreshConfig", table);
    std::set<std::string> urls;
    for (const auto& url : policy_.find("urls")->as_array()) {
        must(is_authored_http_url(url.as_string()) && url_defrag(url.as_string()) == url.as_string(), "urls holds exact http(s) addresses without a fragment");
        must(urls.insert(url.as_string()).second, "urls names each address once");
    }
    must(policy_.integer("max_record_bytes") <= policy_.integer("max_store_bytes"), "max_record_bytes is more than max_store_bytes");
    identity_ = source_refresh_identity(policy_);
    const auto directory = policy_.str("directory");
    if (!PrivateDatabase::exists(directory, "versions.sqlite") && policy_.find("create_if_missing")->as_bool()) {
        auto db = open(true);
        db->transaction([&] {
            db->script("CREATE TABLE metadata(id INTEGER PRIMARY KEY CHECK(id=1),recipe TEXT NOT NULL,records INTEGER NOT NULL,bytes INTEGER NOT NULL,head TEXT);"
                     "CREATE TABLE versions(sequence INTEGER PRIMARY KEY,id TEXT UNIQUE NOT NULL,partition TEXT NOT NULL,previous TEXT,captured REAL NOT NULL,payload BLOB NOT NULL);"
                     "CREATE INDEX source_partition ON versions(partition,sequence);");
            db->query("INSERT INTO metadata VALUES(1,?,0,0,NULL)").text(identity_).run();
        });
        db->seal_directory();
    }
    check(*open(false));
}

SourceVersions::~SourceVersions() = default;

std::unique_ptr<PrivateDatabase> SourceVersions::open(bool create) const {
    return std::make_unique<PrivateDatabase>(policy_.str("directory"), "versions.sqlite", policy_.find("database_timeout_seconds")->as_number(), create);
}

bool SourceVersions::wants(const std::string& url) const {
    const auto& urls = policy_.find("urls")->as_array();
    return std::find(urls.begin(), urls.end(), Value(url)) != urls.end();
}

SourceVersions::Head SourceVersions::check(PrivateDatabase& db) const {
    db.check();
    auto meta = db.query("SELECT recipe,records,bytes,head FROM metadata WHERE id=1");
    must(meta.step(), "the store has no head");
    must(meta.bytes(0) == identity_, "the store was made under other settings than these; keep the settings, or name a new directory");
    Head head;
    std::string previous;
    long long largest = 0;
    auto rows = db.query("SELECT sequence,id,previous,captured,length(payload) FROM versions ORDER BY sequence");
    while (rows.step()) {
        must(rows.number(0) == head.count && (rows.null(2) ? "" : rows.bytes(2)) == previous && rows.real_at(3) >= head.captured, "the chain of versions is broken");
        previous = rows.bytes(1);
        head.captured = rows.real_at(3);
        head.bytes += rows.number(4);
        largest = std::max(largest, rows.number(4));
        ++head.count;
    }
    must(head.count == meta.number(1) && head.bytes == meta.number(2) && previous == (meta.null(3) ? "" : meta.bytes(3)), "the end of the chain is missing");
    must(head.count <= policy_.integer("max_versions") && head.bytes <= policy_.integer("max_store_bytes") && largest <= policy_.integer("max_record_bytes"), "the store holds more than its settings allow");
    head.id = previous;
    return head;
}

bool SourceVersions::holds(const std::string& url, const std::string& route, const std::string& asked_as) const {
    return record::given(newest(url, route, asked_as), "page");
}

Value SourceVersions::newest(const std::string& url, const std::string& route, const std::string& asked_as) const {
    std::lock_guard lock(mu_);
    const auto db = open(false);
    Value found;
    db->transaction([&] {
        check(*db);
        auto last = db->query(std::string(kColumns) + "WHERE partition=? ORDER BY sequence DESC LIMIT 1");
        last.text(record::digest(key_of(url, route, asked_as)));
        if (last.step()) found = decoded(last);
    });
    return found;
}

Value SourceVersions::latest(const std::string& url, const std::string& route, const std::string& asked_as) const {
    auto found = newest(url, route, asked_as);
    const auto age = found.is_object() ? now_() - found.find("captured_at")->as_number() : -1;
    if (!record::given(found, "page") || age < 0 || age > policy_.find("max_validator_age_seconds")->as_number()) return {};
    const auto& headers = found.find("page")->find("headers")->as_array();
    return std::any_of(headers.begin(), headers.end(), [](const auto& one) { return one.as_array()[0].as_string() == "etag" || one.as_array()[0].as_string() == "last-modified"; }) ? found : Value();
}

Value SourceVersions::use_of(const Value& record) const {
    return ai::fields({{"schema", "ghimera.source-refresh-use/1"}, {"policy_sha256", identity_}, {"record_sha256", record::digest(record)}, {"source_url", record.find("key")->str("url")},
                       {"source_sha256", sha256_hex(record::unpack(record.find("page")->str("body")))}, {"captured_at", *record.find("captured_at")}, {"checked_at", now_()}, {"observation", "conditional_304"}});
}

void SourceVersions::keep(const std::string& url, const std::string& route, const std::string& asked_as, const Response& response) {
    if (response.status == 304) return;  // the version kept last is the page
    const bool whole = response.status == 200 && response.final_url == url && response.hops.empty() && !response.truncated && may_be_reused(response);
    const auto key = key_of(url, route, asked_as);
    const auto partition = record::digest(key);
    const auto page = whole ? page_of(url, response) : Value();
    std::lock_guard lock(mu_);
    const auto db = open(false);
    db->transaction([&] {
        const auto head = check(*db);
        auto last = db->query(std::string(kColumns) + "WHERE partition=? ORDER BY sequence DESC LIMIT 1");
        last.text(partition);
        if (last.step()) {
            const auto record = decoded(last);
            const auto* before = record.find("page");
            if (before->is_null() ? !whole : whole && before->str("body") == page.str("body")) return;  // nothing new
        } else if (!whole) return;
        const double now = now_();
        must(now >= head.captured, "the clock is behind the version kept last");
        auto record = Value::object();
        record.set("schema", "ghimera.source-refresh-record/1");
        record.set("sequence", head.count);
        record.set("previous_sha256", head.count ? Value(head.id) : Value());
        record.set("key", key);
        record.set("captured_at", now);
        record.set("page", page);
        record = record::read("SourceRefreshRecord", record);
        const auto payload = record::text(record);
        const auto size = static_cast<long long>(payload.size());
        must(size <= policy_.integer("max_record_bytes"), "the page is over max_record_bytes");
        must(head.count < policy_.integer("max_versions") && head.bytes + size <= policy_.integer("max_store_bytes"),
             "the store is full (max_versions, max_store_bytes); nothing older is deleted to make room");
        const auto id = record::digest(record);
        auto insert = db->query("INSERT INTO versions VALUES(?,?,?,?,?,?)");
        insert.integer(head.count).text(id).text(partition);
        (head.count ? insert.text(head.id) : insert.null()).real(now).blob(payload).run();
        db->query("UPDATE metadata SET records=?,bytes=?,head=? WHERE id=1").integer(head.count + 1).integer(head.bytes + size).text(id).run();
    });
}

std::vector<Value> SourceVersions::versions() const {
    std::lock_guard lock(mu_);
    const auto db = open(false);
    std::vector<Value> out;
    db->transaction([&] {
        check(*db);
        auto rows = db->query(std::string(kColumns) + "ORDER BY sequence");
        while (rows.step()) out.push_back(decoded(rows));
    });
    return out;
}

int source_versions_command(const std::vector<std::string>& arguments, std::ostream& out) {
    std::string config, url, save;
    for (size_t i = 0; i < arguments.size(); i += 2) {
        auto* to = arguments[i] == "--config" ? &config : arguments[i] == "--url" ? &url : arguments[i] == "--save" ? &save : nullptr;
        if (!to || i + 1 == arguments.size()) { out << kUsage; return 2; }
        *to = arguments[i + 1];
    }
    if (config.empty()) { out << kUsage; return 2; }
    const auto versions = SourceVersions(config).versions();
    if (!save.empty()) {
        if (path_exists(save)) throw std::runtime_error("--save makes a new folder, and " + save + " is there already");
        make_dirs(save, 0700);
    }
    for (const auto& record : versions) {
        const auto address = record.find("key")->str("url");
        if (!url.empty() && address != url) continue;
        const auto* page = record.find("page");
        auto line = Value::object();
        line.set("version", record.integer("sequence"));
        line.set("captured_at", utc_iso(record.find("captured_at")->as_number()));
        line.set("url", address);
        if (page->is_null()) line.set("note", "an answer that may not be reused; its content is not kept");
        else {
            const auto body = record::unpack(page->str("body"));
            line.set("content_type", page->str("content_type"));
            line.set("bytes", static_cast<long long>(body.size()));
            line.set("sha256", sha256_hex(body));
            if (!save.empty()) write_file_atomic(save + "/" + std::to_string(record.integer("sequence")) + "." + sha256_hex(body), body);
        }
        out << json::dump(line) << "\n";
    }
    return 0;
}

}  // namespace ghn
