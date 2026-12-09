// The feed sink: create-only, read back, dedup, daily cap with spill, the US-persons hold, the
// terms decision every item names, selection before storage, raw bytes by digest.
#include <sys/stat.h>

#include <algorithm>

#include "item.hpp"
#include "policy.hpp"
#include "sink.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

std::string temp_dir();
json::Value valid_item();
static const std::string kFix = GHN_FIXTURES;

struct LiveStore : ObjectStore {  // a "live" store in memory, to exercise the live-only rules
    std::map<std::string, std::string> objects;
    bool corrupt = false;
    bool put_new(const std::string& key, const std::string& payload, const std::string&) override {
        if (objects.count(key)) return false;
        objects[key] = payload;
        return true;
    }
    std::string read(const std::string& key) override {
        std::string v = objects.at(key);
        if (corrupt) v += "x";
        return v;
    }
    bool live() const override { return true; }
    std::string describe() const override { return "memory"; }
};

json::Value item_n(int n) {
    json::Value it = valid_item();
    it.set("item_id", "forum_web.fivech.x" + std::to_string(n));
    return it;
}

TEST(a_batch_is_written_once_and_read_back) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions d;
    d.load_file(kFix + "/decisions.toml");
    DirectoryStore store(dir + "/out");
    SinkConfig c;
    c.state_dir = dir + "/state";
    FeedSink sink(c, store, state, d);
    double now = parse_instant("2026-12-09T10:00:00Z").value();
    std::vector<json::Value> items{item_n(1), item_n(2), item_n(1)};
    json::Value r = sink.write("forum_web", items, {}, now);
    CHECK_EQ(r.integer("written"), 2);
    CHECK_EQ(r.integer("duplicates"), 1);
    std::string key = r.find("keys")->as_array()[0].str("key");
    CHECK(starts_with(key, "platform-curated/external/forum_web/2026/12/09/ghimera-native."));
    CHECK(ends_with(key, ".items.jsonl.gz"));
    std::string body = gunzip(read_file(dir + "/out/" + key));
    CHECK_EQ(split(body, '\n').size(), size_t(3));  // two lines and the final newline
    CHECK(starts_with(body, "{\"schema\":\"taipan.external-item/2\""));
    struct stat st;
    stat((dir + "/out/" + key).c_str(), &st);
    CHECK_EQ(st.st_mode & 0777, 0600u);
    // the same batch again is the same key: create-only, and the read-back says it is the same bytes
    json::Value again = sink.write("forum_web", {item_n(1), item_n(2)}, {}, now);
    CHECK_EQ(again.find("keys")->as_array()[0].str("key"), key);
}

TEST(the_daily_cap_spills_instead_of_losing) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions d;
    d.load_file(kFix + "/decisions.toml");
    DirectoryStore store(dir + "/out");
    SinkConfig c;
    c.daily_cap = 3;
    c.state_dir = dir + "/state";
    FeedSink sink(c, store, state, d);
    double now = parse_instant("2026-12-09T10:00:00Z").value();
    json::Value a = sink.write("forum_web", {item_n(1), item_n(2)}, {}, now);
    json::Value b = sink.write("forum_web", {item_n(3), item_n(4), item_n(5)}, {}, now);
    CHECK_EQ(a.integer("written"), 2);
    CHECK_EQ(b.integer("written"), 1);
    CHECK_EQ(b.integer("capped"), 2);
    CHECK_EQ(b.integer("spilled"), 2);
    CHECK(read_file(dir + "/state/spill/forum_web/2026-12-09.jsonl").find("x5") != std::string::npos);
    json::Value next_day = sink.write("forum_web", {item_n(6)}, {}, now + 86400);
    CHECK_EQ(next_day.integer("written"), 1);  // a new UTC day, a new cap
}

TEST(the_sink_refuses_what_the_platform_would_refuse) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions d;
    d.load_file(kFix + "/decisions.toml");
    LiveStore store;
    SinkConfig c;
    FeedSink sink(c, store, state, d);
    double now = parse_instant("2026-12-09T10:00:00Z").value();
    auto code = [&](const std::string& source, json::Value it) {
        try {
            sink.write(source, {it}, {}, now);
        } catch (const SinkRefused& e) {
            return e.code();
        }
        return std::string("written");
    };
    CHECK_EQ(code("forum_web", item_n(1)), std::string("written"));
    json::Value undecided = item_n(2);
    undecided.find("provenance")->set("terms_decision_id", "nobody.decided");
    CHECK_EQ(code("forum_web", undecided), std::string("terms_undecided"));
    json::Value wrong = item_n(3);
    CHECK_EQ(code("ptt", wrong), std::string("wrong_source"));
    json::Value rude_without = item_n(4);
    rude_without.set("record_source", "ptt");
    rude_without.find("provenance")->set("terms_decision_id", "test.ptt");  // robots = obey
    CHECK_EQ(code("ptt", rude_without), std::string("terms_refused"));
    json::Value held = item_n(5);
    held.set("record_source", "youtube");
    CHECK_EQ(code("youtube", held), std::string("uspi_held"));
    json::Value collector = item_n(6);
    collector.find("provenance")->set("collector", "someone-else");
    CHECK_EQ(code("forum_web", collector), std::string("wrong_collector"));
    store.corrupt = true;
    CHECK_EQ(code("forum_web", item_n(7)), std::string("readback_mismatch"));
}

TEST(a_named_uspi_ruling_releases_a_held_source) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions d;
    d.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"yt\"\nsources = [\"youtube\"]\nhosts = [\"www.youtube.com\"]\n"
                "decision = \"collect\"\nrobots = \"api_terms\"\n");
    LiveStore store;
    SinkConfig c;
    c.uspi_ruling = "owner 3 Dec 2026, d-uspi-90-day-hash";
    FeedSink sink(c, store, state, d);
    json::Value it = valid_item();
    it.set("record_source", "youtube");
    it.find("provenance")->set("terms_decision_id", "yt");
    it.find("provenance")->set("robots", "api_terms");
    json::Value r = sink.write("youtube", {it}, {}, parse_instant("2026-12-09T10:00:00Z").value());
    CHECK_EQ(r.integer("written"), 1);
}

TEST(selection_happens_before_storage) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions d;
    d.load_file(kFix + "/decisions.toml");
    DirectoryStore store(dir + "/out");
    SinkConfig c;
    c.languages = {"zh"};
    FeedSink sink(c, store, state, d);
    json::Value r = sink.write("forum_web", {item_n(1)}, {}, parse_instant("2026-12-09T10:00:00Z").value());
    CHECK_EQ(r.integer("written"), 0);
    CHECK_EQ(r.integer("not_selected"), 1);
}

TEST(raw_bytes_are_kept_by_digest_and_named_on_the_item) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions d;
    d.load_file(kFix + "/decisions.toml");
    DirectoryStore store(dir + "/out");
    SinkConfig c;
    c.raw_store = true;
    FeedSink sink(c, store, state, d);
    std::string page = "<html>raw page</html>";
    json::Value it = item_n(1);
    json::Value pr = json::Value::object();
    json::Value raw = json::Value::object();
    raw.set("sha256", sha256_hex(page));
    raw.set("bytes", static_cast<long long>(page.size()));
    pr.set("raw", raw);
    it.set("provider_record", pr);
    json::Value r = sink.write("forum_web", {it}, {RawBody{sha256_hex(page), "text/html", page, "forum_web"}},
                               parse_instant("2026-12-09T10:00:00Z").value());
    CHECK_EQ(r.integer("raw_objects"), 1);
    std::string raw_key = "platform-curated/external/raw/forum_web/2026/12/09/" + sha256_hex(page) + ".html.gz";
    CHECK_EQ(gunzip(read_file(dir + "/out/" + raw_key)), page);
    std::string batch = gunzip(read_file(dir + "/out/" + r.find("keys")->as_array()[0].str("key")));
    CHECK(batch.find(raw_key) != std::string::npos);
}

TEST(s3_puts_are_create_only) {
    auto h = s3_put_headers("payload", "application/gzip", "");
    CHECK(std::find(h.begin(), h.end(), "If-None-Match: *") != h.end());
    CHECK(std::find(h.begin(), h.end(), "x-amz-content-sha256: " + sha256_hex("payload")) != h.end());
    auto t = s3_put_headers("p", "application/gzip", "TOKEN");
    CHECK_EQ(t.size(), h.size() + 1);
}
