// The feed sink: create-only, read back, dedup, daily cap with spill, the US-persons hold, the
// terms decision every item names, selection before storage, raw bytes by digest.
#include <sys/stat.h>
#include <sqlite3.h>

#include <algorithm>

#include "item.hpp"
#include "policy.hpp"
#include "sink.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"
#include "video_channel.hpp"
#include "video_import.hpp"

using namespace ghn;

std::string temp_dir();
json::Value valid_item();
static const std::string kFix = GHN_FIXTURES;

struct LiveStore : ObjectStore {  // a "live" store in memory, to exercise the live-only rules
    std::map<std::string, std::string> objects;
    bool corrupt = false;
    std::string corrupt_suffix;
    bool put_new(const std::string& key, const std::string& payload, const std::string&) override {
        if (objects.count(key)) return false;
        objects[key] = payload;
        return true;
    }
    std::string read(const std::string& key) override {
        std::string v = objects.at(key);
        if (corrupt && ends_with(key, corrupt_suffix)) v += "x";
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
    CHECK(starts_with(key, "external/forum_web/2026/12/09/ghimera-native."));
    CHECK(ends_with(key, ".items.jsonl.gz"));
    std::string body = gunzip(read_file(dir + "/out/" + key));
    CHECK_EQ(split(body, '\n').size(), size_t(3));  // two lines and the final newline
    CHECK(starts_with(body, "{\"schema\":\"ghimera.external-item/2\""));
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
    auto unprotected = rude_without;
    unprotected.find("provider_record")->set("ptt_origin", json::Value::array());
    CHECK_EQ(code("ptt", unprotected), std::string("origin_evidence_destination"));
    json::Value held = item_n(5);
    held.set("record_source", "youtube");
    CHECK_EQ(code("youtube", held), std::string("person_held"));
    json::Value collector = item_n(6);
    collector.find("provenance")->set("collector", "someone-else");
    CHECK_EQ(code("forum_web", collector), std::string("wrong_collector"));
    store.corrupt = true;
    CHECK_EQ(code("forum_web", item_n(7)), std::string("readback_mismatch"));
}

TEST(a_named_person_ruling_releases_a_held_source) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions d;
    d.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"yt\"\nsources = [\"youtube\"]\nhosts = [\"www.youtube.com\"]\n"
                "decision = \"collect\"\nrobots = \"api_terms\"\n");
    LiveStore store;
    SinkConfig c;
    c.person_ruling = "decided 3 Dec 2026";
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

TEST(staging_selected_rows_keeps_exact_queue_bytes_and_order) {
    const auto dir = temp_dir();
    State state(dir + "/state", true);
    Decisions decisions;
    decisions.load_file(kFix + "/decisions.toml");
    DirectoryStore store(dir + "/out");
    SinkConfig config;
    config.languages = {"en"};
    FeedSink sink(config, store, state, decisions);
    auto first = item_n(1);
    first.set("language", "ko");
    json::Array rows, selected;
    for (int index = 2; index <= 97; ++index) {
        auto item = item_n(index);
        item.set("language", index % 3 ? "en" : "ko");
        item.set("text", "Port \"A\", [terminal]\n부산 " + std::to_string(index));
        if (index % 3) selected.push_back(item);
        rows.push_back(std::move(item));
    }
    state.transaction([&] { sink.stage("forum_web", first, rows, {}); });
    const auto destination = sha256_hex(json::dump(json::Array{store.identity(), config.prefix, config.collector}));
    const auto queue = state.pending_deliveries(destination, "forum_web");
    CHECK_EQ(queue.size(), 1u);
    CHECK_EQ(queue.front().items, json::dump(selected));
    CHECK_EQ(rows.front().str("text"), selected.front().str("text"));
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
    std::string raw_key = "external/raw/forum_web/2026/12/09/" + sha256_hex(page) + ".html.gz";
    CHECK_EQ(gunzip(read_file(dir + "/out/" + raw_key)), page);
    std::string batch = gunzip(read_file(dir + "/out/" + r.find("keys")->as_array()[0].str("key")));
    CHECK(batch.find(raw_key) != std::string::npos);
}

TEST(protected_ptt_original_stays_with_its_rows_across_batches) {
    const auto dir = temp_dir();
    State state(dir + "/state", true);
    Decisions decisions;
    decisions.load_file(kFix + "/decisions.toml");
    DirectoryStore store(dir + "/out");
    SinkConfig config;
    config.batch_max_items = 1;
    config.board_origin_spool = true;
    FeedSink protected_sink(config, store, state, decisions);
    const std::string page = "<html>original response</html>";
    const RawBody original{sha256_hex(page), "text/html", page, "ptt"};
    auto ordinary = item_n(1);
    ordinary.set("record_source", "ptt");
    ordinary.find("provenance")->set("terms_decision_id", "test.ptt");
    ordinary.find("provenance")->set("robots", "allowed");
    json::Value raw = json::Value::object();
    raw.set("sha256", original.sha256);
    raw.set("bytes", static_cast<long long>(original.body.size()));
    ordinary.find("provider_record")->set("raw", raw);
    auto restricted = ordinary;
    restricted.set("item_id", "ptt.restricted");
    restricted.find("provider_record")->set("ptt_origin", json::Value::array());
    state.transaction([&] { protected_sink.stage("ptt", ordinary, {restricted}, original); });
    const double now = parse_instant("2026-12-09T10:00:00Z").value();
    config.board_origin_spool = false;
    FeedSink disabled_sink(config, store, state, decisions);
    try {
        disabled_sink.drain_one("ptt", now);
        CHECK(false);
    } catch (const SinkRefused& e) {
        CHECK_EQ(e.code(), std::string("origin_evidence_destination"));
    }
    CHECK_EQ(state.workload_counts().delivery_items, 2);
    CHECK_EQ(state.workload_counts().delivery_reservations, 0);
    const auto ordinary_batch = protected_sink.drain_one("ptt", now);
    CHECK_EQ(ordinary_batch.integer("raw_objects"), 0);
    const auto protected_batch = protected_sink.drain_one("ptt", now);
    CHECK_EQ(protected_batch.integer("raw_objects"), 1);
    const auto protected_key = protected_batch.find("keys")->as_array()[0].str("key");
    const auto row = json::parse(gunzip(store.read(protected_key)));
    const auto raw_key = row.find("provider_record")->find("raw")->str("key");
    CHECK_EQ(gunzip(store.read(raw_key)), original.body);
    CHECK(!protected_sink.pending("ptt"));
}

TEST(s3_puts_are_create_only) {
    auto h = s3_put_headers("payload", "application/gzip", "");
    CHECK(std::find(h.begin(), h.end(), "If-None-Match: *") != h.end());
    CHECK(std::find(h.begin(), h.end(), "x-amz-content-sha256: " + sha256_hex("payload")) != h.end());
    auto t = s3_put_headers("p", "application/gzip", "TOKEN");
    CHECK_EQ(t.size(), h.size() + 1);
}

TEST(small_private_responses_promote_to_a_shared_original_and_survive_settlement) {
    State state(temp_dir() + "/state", true);
    const std::string body{"a\0b", 3};
    const auto sha = sha256_hex(body);
    const auto items = "[\"" + std::string(2048, 'A') + "\"]";
    auto stage = [&](const char* owner) {
        state.transaction([&] { state.stage_delivery(owner, "s", items, 1, sha, "application/octet-stream", body, true); });
    };
    stage("one");
    auto first = state.pending_deliveries("one", "s").at(0);
    CHECK_EQ(state.delivery_raw_body(first), body);
    first.count = 1;
    state.transaction([&] { state.prepare_delivery(first.id, 1, 10); });
    stage("two");
    CHECK_EQ(state.delivery_raw_body(first), body);
    state.transaction([&] { state.settle_delivery(first, 1); });
    auto second = state.pending_deliveries("two", "s").at(0);
    CHECK_EQ(second.items, items);
    CHECK_EQ(state.delivery_raw_body(second), body);
    second.count = 1;
    state.transaction([&] {
        state.prepare_delivery(second.id, 1, 20);
        state.settle_delivery(second, 1);
    });
    CHECK_THROWS(state.delivery_raw_body(second));
}

TEST(outbox_reads_only_the_groups_needed_and_counts_partial_rows) {
    State state(temp_dir() + "/state", true);
    state.transaction([&] {
        for (int i = 0; i < 3; ++i) state.stage_delivery("d", "s", "[1,2,3]", 3, "", "", "");
    });
    CHECK_EQ(state.pending_deliveries("d", "s").size(), 3u);
    CHECK_EQ(state.pending_deliveries("d", "s", 3).size(), 1u);
    CHECK_EQ(state.pending_deliveries("d", "s", 4).size(), 2u);
    auto head = state.pending_deliveries("d", "s", 2).front();
    head.count = 2;
    state.transaction([&] {
        state.prepare_delivery(head.id, head.count, 10);
        state.settle_delivery(head, 3);
    });
    CHECK_EQ(state.pending_deliveries("d", "s", 1).size(), 1u);
    CHECK_EQ(state.pending_deliveries("d", "s", 2).size(), 2u);
    CHECK_EQ(state.pending_delivery_items("d", "s"), 7);
}

TEST(outbox_retries_the_same_batch_after_restart_and_defers_excess_to_the_next_day) {
    std::string dir = temp_dir();
    Decisions decisions;
    decisions.load_file(kFix + "/decisions.toml");
    LiveStore store;
    SinkConfig config;
    config.daily_cap = 2;
    config.raw_store = true;
    const std::string bytes("original\0bytes", 14);
    const RawBody original{sha256_hex(bytes), "text/html", bytes, "forum_web"};
    const double now = parse_instant("2026-12-09T23:59:00Z").value();
    {
        State state(dir + "/state", true);
        FeedSink sink(config, store, state, decisions);
        state.transaction([&] {
            sink.stage("forum_web", item_n(1), {}, original);
            sink.stage("forum_web", item_n(2), {}, original);
            sink.stage("forum_web", item_n(3), {}, original);
        });
        CHECK_EQ(state.workload_counts().delivery_items, 3);
        CHECK_EQ(state.workload_counts().delivery_reservations, 0);
        // The batch exists remotely before the first successful readback.
        store.corrupt = true;
        store.corrupt_suffix = ".items.jsonl.gz";
        try {
            sink.drain_one("forum_web", now);
            CHECK(false);
        } catch (const SinkRefused& e) {
            CHECK_EQ(e.code(), std::string("readback_mismatch"));
        }
        CHECK(sink.pending("forum_web"));
        CHECK_EQ(state.workload_counts().delivery_items, 3);
        CHECK_EQ(state.workload_counts().delivery_reservations, 2);
        CHECK_EQ(state.written_on("forum_web", config.collector, utc_day(now)), 0);
    }
    const auto objects_after_first_put = store.objects.size();
    CHECK_EQ(objects_after_first_put, size_t(2));  // raw body and batch
    // Resume a reservation whose bytes were stored inline by an older writer.
    config.batch_max_items = 1;  // the original reservation still has two rows
    sqlite3* legacy = nullptr;
    const auto opened = sqlite3_open_v2((dir + "/state/watch-state.sqlite3").c_str(), &legacy, SQLITE_OPEN_READWRITE, nullptr);
    CHECK_EQ(opened, SQLITE_OK);
    if (opened == SQLITE_OK) {
        CHECK_EQ(sqlite3_exec(legacy,
            "UPDATE native_outbox SET raw_body=(SELECT body FROM native_outbox_raw WHERE sha=raw_sha);"
            "DELETE FROM native_outbox_raw;", nullptr, nullptr, nullptr), SQLITE_OK);
    }
    sqlite3_close(legacy);
    store.corrupt = false;
    {
        State state(dir + "/state");
        FeedSink sink(config, store, state, decisions);
        const double tomorrow = now + 120;
        auto retry = sink.drain_one("forum_web", tomorrow);
        CHECK_EQ(retry.integer("written"), 2);
        CHECK_EQ(store.objects.size(), objects_after_first_put);
        const auto key = retry.find("keys")->as_array().front().str("key");
        CHECK(key.find("/2026/12/09/") != std::string::npos);
        CHECK_EQ(state.written_on("forum_web", config.collector, utc_day(now)), 2);
        CHECK(sink.pending("forum_web"));
        CHECK_EQ(state.workload_counts().delivery_entries, 1);
        CHECK_EQ(state.workload_counts().delivery_items, 1);
        auto remainder = sink.drain_one("forum_web", tomorrow);
        CHECK_EQ(remainder.integer("written"), 1);
        CHECK_EQ(state.written_on("forum_web", config.collector, utc_day(tomorrow)), 1);
        CHECK(!sink.pending("forum_web"));
    }
}

TEST(outbox_stage_and_acquisition_version_roll_back_together) {
    std::string dir = temp_dir();
    State state(dir + "/state", true);
    Decisions decisions;
    decisions.load_file(kFix + "/decisions.toml");
    LiveStore store;
    FeedSink sink({}, store, state, decisions);
    try {
        state.transaction([&] {
            sink.stage("forum_web", item_n(1), {}, {});
            state.save_item("watch", "key", "item", "url", "", "", "digest", 1, 0, true, false);
            throw std::runtime_error("interrupted commit");
        });
    } catch (const std::runtime_error&) {}
    CHECK(!sink.pending("forum_web"));
    CHECK(!state.item("watch", "key"));
    CHECK(store.objects.empty());
}

TEST(overlapping_outlet_runs_keep_fifo_reservations_and_share_the_source_cap) {
    State state(temp_dir() + "/state", true);
    Decisions decisions;
    decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.outlet"
sources = ["outlet_fetch"]
hosts = ["outlet.test"]
decision = "collect"
robots = "obey"
)");
    LiveStore store;
    const double now = parse_instant("2026-12-09T20:00:00Z").value();
    const std::string first_run = "first-0000000000000001";
    const std::string second_run = "second-0000000000000001";
    for (const auto* id : {"first", "second"})
        state.control_set("collections", id, R"({"mode":"standing","active_run":"0000000000000001"})");
    SinkConfig shared;
    shared.daily_cap = 2;
    shared.standing_run_id = second_run;
    shared.shared_standing_queue = true;
    FeedSink sink(shared, store, state, decisions);
    auto stage = [&](int number, const std::string& run) {
        auto item = item_n(number);
        item.set("record_source", "outlet_fetch");
        item.set("item_id", "outlet_fetch.test." + std::to_string(number));
        item.set("url", "https://outlet.test/" + std::to_string(number));
        item.find("provenance")->set("terms_decision_id", "test.outlet");
        item.find("provenance")->set("robots", "allowed");
        auto watch = json::Value::object();
        watch.set("run_id", run);
        item.set("watch", std::move(watch));
        sink.stage("outlet_fetch", item, {}, {});
    };
    stage(1, first_run);
    stage(2, second_run);
    stage(3, first_run);

    store.corrupt = true;
    store.corrupt_suffix = ".items.jsonl.gz";
    try {
        sink.drain_one("outlet_fetch", now);
        CHECK(false);
    } catch (const SinkRefused& error) {
        CHECK_EQ(error.code(), std::string("readback_mismatch"));
    }
    CHECK_EQ(state.workload_counts().delivery_reservations, 1);
    CHECK_EQ(store.objects.size(), size_t(1));
    const auto reserved_key = store.objects.begin()->first;
    store.corrupt = false;
    auto earlier = shared;
    earlier.shared_standing_queue = false;
    earlier.standing_run_id = first_run;
    FeedSink rollback(earlier, store, state, decisions);
    auto retry = rollback.drain_one("outlet_fetch", now + 1);
    CHECK_EQ(retry.integer("written"), 1);
    CHECK_EQ(retry.find("keys")->as_array().front().str("key"), reserved_key);
    CHECK_EQ(sink.drain_one("outlet_fetch", now + 2).integer("written"), 1);
    CHECK(sink.drain_one("outlet_fetch", now + 3).is_null());
    CHECK_EQ(state.workload_counts().delivery_items, 1);
    CHECK_EQ(sink.drain_one("outlet_fetch", now + 86400).integer("written"), 1);
    CHECK(!sink.pending("outlet_fetch"));
    CHECK_EQ(state.control_list(standing_delivery_receipts(first_run), "", 10).size(), size_t(2));
    CHECK_EQ(state.control_list(standing_delivery_receipts(second_run), "", 10).size(), size_t(1));
}

TEST(outbox_retries_an_unresolved_media_manifest_before_settling_the_batch) {
    const auto dir = temp_dir();
    State state(dir + "/state", true);
    Decisions decisions;
    decisions.load_file(kFix + "/decisions.toml");
    LiveStore store;
    FeedSink sink({}, store, state, decisions);
    auto item = item_n(1);
    item.set("media_refs", json::parse(R"([{
        "ordinal":0, "kind_index":0, "kind":"image", "outcome":"withheld_person"
    }])"));
    sink.stage("forum_web", item, {}, {});
    const auto now = parse_instant("2026-12-09T10:00:00Z").value();
    store.corrupt = true;
    store.corrupt_suffix = ".jsonl";
    try {
        sink.drain_one("forum_web", now);
        CHECK(false);
    } catch (const SinkRefused& error) {
        CHECK_EQ(error.code(), std::string("readback_mismatch"));
    }
    CHECK(sink.pending("forum_web"));
    CHECK_EQ(store.objects.size(), size_t(2));
    store.corrupt = false;
    auto receipt = sink.drain_one("forum_web", now + 86400);
    CHECK_EQ(store.objects.size(), size_t(2));
    CHECK_EQ(receipt.integer("written"), 1);
    CHECK(!sink.pending("forum_web"));
    const auto& key = receipt.find("keys")->as_array().front();
    const auto& manifest = key.find("media_manifests")->as_array().front();
    CHECK(starts_with(manifest.str("key"), "media/v1/unresolved/2026-12-09/"));
    const auto body = store.objects.at(manifest.str("key"));
    CHECK_EQ(sha256_hex(body), manifest.str("sha256"));
    const auto binding = json::parse(body);
    CHECK_EQ(binding.str("schema"), std::string("ghimera.media-binding/1"));
    CHECK_EQ(binding.str("occurrence_id"), std::string("forum_web:forum_web.fivech.x1"));
    CHECK_EQ(binding.str("filed_month"), std::string("2026-12-01"));
    CHECK_EQ(binding.integer("record_id"), 0);
    CHECK_EQ(binding.str("outcome"), std::string("withheld_person"));
    CHECK(!binding.has("vendor_url"));
}

TEST(comment_queue_migration_reads_compressed_rows_and_preserves_reserved_and_mixed_batches) {
    struct CompressedQueue {
        const char* name = "GHIMERA_OUTBOX_STORAGE";
        std::string previous = env(name);
        CompressedQueue() { setenv(name, "gzip", 1); }
        ~CompressedQueue() {
            if (previous.empty()) unsetenv(name);
            else setenv(name, previous.c_str(), 1);
        }
    };
    const auto dir = temp_dir();
    const auto row = [&](const char* stream) {
        auto item = item_n(1);
        item.set("record_source", "youtube");
        item.set("collected_via", stream);
        item.set("text", std::string(8192, 'w'));
        return json::dump(item);
    };
    const auto comment = row("comments");
    const auto other = row("watchlist");
    {
        State state(dir + "/state", true);
        {
            CompressedQueue enabled;
            state.stage_delivery("old", "youtube", "[" + comment + "]", 1, "", "", "");
            const auto pending = state.pending_deliveries("old", "youtube");
            state.prepare_delivery(pending.at(0).id, 1, 100);
            state.stage_delivery("old", "youtube", "[" + comment + "," + other + "]", 2, "", "", "");
            state.stage_delivery("old", "youtube", "[" + comment + "," + comment + "]", 2, "", "", "");
            state.stage_delivery("old", "another", "[" + comment + "]", 1, "", "", "");
        }
        state.stage_delivery("old", "youtube", R"([{"collected_via":"comments"}])", 1, "", "", "");
    }
    State reopened(dir + "/state");
    for (int attempt = 0; attempt < 2; ++attempt) {
        reopened.partition_comment_rows("old", "new", "youtube");
        CHECK_EQ(reopened.pending_delivery_items("new", "youtube"), 3);
        CHECK_EQ(reopened.pending_delivery_items("old", "youtube"), 3);
        CHECK_EQ(reopened.pending_delivery_items("old", "another"), 1);
        CHECK_EQ(reopened.pending_deliveries("old", "youtube").at(0).count, 1);
    }
    reopened.partition_comment_rows("old", "separate", "another");
    CHECK_EQ(reopened.pending_delivery_items("separate", "another"), 1);
    CHECK_EQ(reopened.pending_delivery_items("old", "another"), 0);
    CHECK_EQ(reopened.pending_delivery_items("separate", "youtube"), 0);
    CHECK_EQ(reopened.pending_delivery_items("old", "youtube"), 3);
}

TEST(youtube_outbox_preserves_an_old_batch_and_drains_each_capped_stream) {
    const auto dir = temp_dir();
    Decisions decisions;
    decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.youtube"
sources = ["youtube"]
hosts = ["video.example.test"]
decision = "collect"
robots = "obey"
)");
    LiveStore store;
    SinkConfig config;
    config.person_ruling = "decided";
    config.daily_cap = 2;
    auto video_item = [](int id, const char* stream) {
        auto item = item_n(id);
        item.set("record_source", "youtube");
        item.set("collected_via", stream);
        item.find("provenance")->set("terms_decision_id", "test.youtube");
        item.find("provenance")->set("robots", "allowed");
        return item;
    };
    auto now = parse_instant("2026-12-09T10:00:00Z").value();
    std::string original_key;
    {
        State state(dir + "/state", true);
        FeedSink old(config, store, state, decisions);
        old.stage("youtube", video_item(1, "comments"), {}, {});
        old.stage("youtube", video_item(2, "watchlist"), {}, {});
        old.stage("youtube", video_item(3, "comments"), {}, {});
        store.corrupt = true;
        store.corrupt_suffix = ".gz";
        CHECK_THROWS(old.drain_one("youtube", now));
        CHECK_EQ(store.objects.size(), size_t(1));
        original_key = store.objects.begin()->first;
        store.corrupt = false;
    }
    {
        State reopened(dir + "/state");
        config.daily_cap = 1;
        config.video_comment_daily_cap = 1;
        FeedSink sink(config, store, reopened, decisions);
        sink.stage("youtube", video_item(4, "comments"),
                   json::Array{video_item(5, "watchlist"), video_item(6, "watchlist")}, {});
        const double next_day = now + 86400;
        const auto reserved = sink.drain_one("youtube", next_day);
        CHECK_EQ(reserved.integer("written"), 2);
        CHECK_EQ(reserved.find("keys")->as_array().front().str("key"), original_key);
        CHECK_EQ(store.objects.size(), size_t(1));
        const auto comments = config.collector + kVideoCommentQuotaSuffix;
        CHECK_EQ(reopened.written_on("youtube", config.collector, utc_day(now)), 1);
        CHECK_EQ(reopened.written_on("youtube", comments, utc_day(now)), 1);
        const auto first_video = sink.drain_one("youtube", next_day);
        CHECK_EQ(first_video.integer("written"), 1);
        CHECK(!first_video.has("stream"));
        const auto first_comment = sink.drain_one("youtube", next_day);
        CHECK_EQ(first_comment.integer("written"), 1);
        CHECK_EQ(first_comment.str("stream"), "youtube_comments");
        auto object = first_comment.find("keys")->as_array().front().str("key");
        CHECK(gunzip(store.read(object)).find("x3") != std::string::npos);
        CHECK_EQ(sink.comment_delivery_room("youtube", next_day), 0);
        CHECK(sink.drain_one("youtube", next_day).is_null());
        CHECK(sink.pending("youtube"));
        CHECK_EQ(sink.drain_one("youtube", next_day + 86400).integer("written"), 1);
        CHECK_EQ(sink.drain_one("youtube", next_day + 86400).str("stream"), "youtube_comments");
        CHECK(!sink.pending("youtube"));
        CHECK_EQ(store.objects.size(), size_t(5));
    }
}

TEST(youtube_rollback_exports_only_acknowledged_versions_and_preserves_remaining_work) {
    const auto dir = temp_dir();
    State state(dir + "/state", true);
    Decisions decisions;
    decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.youtube"
sources = ["youtube"]
hosts = ["video.example.test", "api.example.test"]
decision = "collect"
robots = "api_terms"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "rollback"
title = "Rollback fixture"
record_source = "youtube"
schedule = "0 0 * * *"
[[sites]]
site_id = "channel-a"
hosts = ["video.example.test", "api.example.test"]
[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/atom"
[sites.seeds.youtube_atom]
channel_id = "channel-a"
canonical_origin = "https://video.example.test"
[sites.seeds.youtube_atom.enrichment]
videos_url = "https://api.example.test/videos"
channels_url = "https://api.example.test/channels"
[sites.seeds.youtube_atom.enrichment.api]
credential_env = "FIXTURE_KEY"
credential_header = "X-Api-Key"
quota_scope = "fixture"
quota_timezone = "America/Los_Angeles"
daily_units = 40
[sites.seeds.youtube_atom.comments]
threads_url = "https://api.example.test/threads"
replies_url = "https://api.example.test/replies"
[sites.seeds.youtube_atom.comments.api]
credential_env = "FIXTURE_KEY"
credential_header = "X-Api-Key"
quota_scope = "fixture"
quota_timezone = "America/Los_Angeles"
daily_units = 40
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
)");
    const std::string videos = R"({"schema":"ghimera.external-collector-state/1","day":"2026-12-09","written_today":3,"cursor":{"channel-a":["video-a"],"_versions":{"video-a":{"digest":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","version":2}},"_api_pending":{"older":{"channel_id":"channel-a","tries":1}}}})";
    const std::string comments = R"({"schema":"ghimera.external-collector-state/1","day":"2026-12-09","written_today":4,"cursor":{"schema":"ghimera.youtube-comments/1","videos":{"video-a":{"channel_id":"channel-a","channel_title":"Fixture","published_at":"2026-12-09T06:00:00Z","found_at":"2026-12-09T07:00:00Z","due":["2026-12-09T13:00:00Z"],"seen":{"old":["2026-12-09T09:00:00Z",2]}}}}})";
    const std::string quota = R"({"schema":"ghimera.youtube-quota/1","days":{"2026-12-09":{"units":10}}})";
    const auto now = parse_instant("2026-12-09T10:00:00Z").value();
    import_video_state(spec, "fixture", videos, comments, quota, &state, now);
    auto deliver = [&](const char* id, int version, bool comment) {
        auto item = valid_item();
        item.set("record_source", "youtube");
        item.set("item_id", id);
        item.set("version", version);
        item.set("url", "https://video.example.test/watch?v=video-a");
        item.set("collected_via", comment ? "comments" : "watchlist");
        item.set("watch", json::parse(comment ? R"({"watch_id":"rollback","extraction":"youtube_comments"})" :
                                              R"({"watch_id":"rollback","extraction":"youtube_videos"})"));
        item.set("community", json::parse(R"({"id":"channel-a","kind":"channel"})"));
        if (comment) {
            item.set("thread", json::parse(R"({"post_id":"old","root_id":"video-a","parent_id":"video-a","post_kind":"reply"})"));
            item.set("provider_record", json::parse(R"({"snippet":{"topLevelComment":{"snippet":{"updatedAt":"2026-12-09T10:00:00Z"}}}})"));
        } else {
            item.set("provider_record", json::parse(R"({"snippet":{"title":"Video","description":"Body","publishedAt":"2026-12-09T06:00:00Z"},"http":{"status":200},"raw":{"bytes":100}})"));
        }
        item.find("provenance")->set("terms_decision_id", "test.youtube");
        item.find("provenance")->set("robots", "api_terms");
        return item;
    };
    auto video = deliver("video-a", 3, false);
    auto edit = deliver("old", 3, true);
    LiveStore store;
    SinkConfig config;
    config.person_ruling = "decided";
    config.video_comment_daily_cap = 10;
    FeedSink sink(config, store, state, decisions);
    state.transaction([&] {
        sink.stage("youtube", video, {}, {});
        sink.stage("youtube", edit, {}, {});
        state.save_item(spec.watch_id, "youtube:video-a", "video-a", video.str("url"), "", "", "native", 3, now, true, false);
        state.save_item(spec.watch_id, "youtube_comment:old", "old", edit.str("url"), "", "", "native", 3, now, true, false);
    });
    auto rollback = [&] { return export_video_state(spec, "fixture", videos, comments, quota, state, now); };
    CHECK_THROWS(rollback());
    store.corrupt = true;
    store.corrupt_suffix = ".gz";
    CHECK_THROWS(sink.drain_one("youtube", now));
    CHECK_THROWS(rollback());
    CHECK(state.control_list("youtube_delivery:rollback").empty());
    store.corrupt = false;
    CHECK_EQ(sink.drain_one("youtube", now).integer("written"), 1);
    CHECK_EQ(sink.drain_one("youtube", now).integer("written"), 1);
    CHECK(!sink.pending("youtube"));
    const auto& site = spec.sites.front();
    const auto& recipe = *site.seeds.front().video_channel;
    const auto scope = video_comment_scope(spec, site, recipe);
    auto saved = json::parse(state.video_visit(scope, "video-a"));
    auto in_flight = saved;
    in_flight.find("progress")->set("thread_pages", 1);
    state.save_video_visit(scope, "video-a", now, json::dump(in_flight));
    CHECK_THROWS(rollback());
    state.save_video_visit(scope, "video-a", now, json::dump(saved));
    state.control_set("api_quota_units", "fixture:2026-12-09", "7");
    state.control_set("api_quota_holds", "fixture:2026-12-09", "1");
    auto package = rollback();
    CHECK_EQ(package.videos.integer("written_today"), 4);
    CHECK_EQ(package.comments.integer("written_today"), 5);
    const auto& cursor = *package.videos.find("cursor");
    CHECK_EQ(cursor.find("_versions")->find("video-a")->integer("version"), 3);
    CHECK_EQ(cursor.find("_api_pending")->find("older")->integer("tries"), 1);
    const auto& visit = *package.comments.find("cursor")->find("videos")->find("video-a");
    CHECK_EQ(visit.find("seen")->find("old")->as_array().front().as_string(), "2026-12-09T10:00:00Z");
    CHECK_EQ(visit.find("seen")->find("old")->as_array().back().as_int(), 3);
    CHECK_EQ(visit.find("due")->as_array().front().as_string(), "2026-12-09T13:00:00Z");
    const auto& exported_day = *package.quota.find("days")->find("2026-12-09");
    CHECK_EQ(exported_day.integer("units"), 17);
    CHECK_EQ(exported_day.str("deferred_until"), "2026-12-10T08:00:00Z");
    auto preview = import_video_state(spec, "fixture", json::dump(package.videos), json::dump(package.comments),
                                        json::dump(package.quota), nullptr, now);
    CHECK_EQ(preview.integer("comment_versions"), 1);
    state.save_item(spec.watch_id, "youtube:unacknowledged", "unacknowledged", video.str("url"), "", "", "native", 1, now, true, false);
    CHECK_THROWS(rollback());
}
