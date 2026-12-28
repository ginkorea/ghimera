// Core pieces: JSON (Python-compatible), text, hashing, URLs, regex, cron, specs, dates, policy,
// pace, items, HTML. Expected values marked "Python" were computed with Ghimera 0.4.20.
#include <unistd.h>
#include <sqlite3.h>
#include <sys/stat.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <filesystem>
#include <stdexcept>

#include "api.hpp"
#include "collector_lease.hpp"
#include "dates.hpp"
#include "durable_links.hpp"
#include "fetch.hpp"
#include "gzip_stream.hpp"
#include "html.hpp"
#include "item.hpp"
#include "json.hpp"
#include "owner_post_comments.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "publisher.hpp"
#include "registry.hpp"
#include "rx.hpp"
#include "schedule.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "url.hpp"
#include "util.hpp"

using namespace ghn;

namespace {

std::string make_temp_dir(const std::filesystem::path& parent, const char* pattern) {
    auto path = (parent / pattern).string();
    if (!mkdtemp(path.data())) throw std::runtime_error("cannot create scratch test state");
    return path;
}

struct TestScratch {
    const std::string root = make_temp_dir(std::filesystem::temp_directory_path(), "ghn-test-XXXXXX");

    ~TestScratch() {
        std::error_code error;
        std::filesystem::remove_all(root, error);
        if (error) std::cerr << "could not remove scratch test state: " << error.message() << '\n';
    }
};

}  // namespace

std::string temp_dir() {
    static const TestScratch scratch;
    return make_temp_dir(scratch.root, "case-XXXXXX");
}

static const std::string kFix = GHN_FIXTURES;

TEST(state_fence_blocks_writers_and_preserves_read_only_verification) {
    for (bool symlink : {false, true}) {
        const auto dir = temp_dir();
        {
            State writer(dir);
            writer.control_set("snapshot", "identity", "retained");
        }
        const auto marker = dir + "/" + recovery_fence;
        if (symlink) std::filesystem::create_symlink("absent", marker);
        else write_private_file_once(marker, "sealed");
        CHECK_THROWS(State(dir, false));
        CHECK_THROWS(CollectorLease().acquire(dir, false));
        State reader(dir, false, true);
        CHECK(reader.control_get("snapshot", "identity") == "retained");
    }
}

TEST(state_schema_updates_are_atomic_and_preserve_existing_page_size) {
    const auto dir = temp_dir(), path = dir + "/watch-state.sqlite3";
    const auto execute = [&](const char* sql) {
        sqlite3* connection = nullptr;
        CHECK_EQ(sqlite3_open(path.c_str(), &connection),SQLITE_OK);
        std::unique_ptr<sqlite3,decltype(&sqlite3_close)> owner(connection,sqlite3_close);
        std::string answer;
        const auto result = sqlite3_exec(connection,sql,[](void* out,int,char** values,char**) {
            *static_cast<std::string*>(out) = values[0];
            return 0;
        },&answer,nullptr);
        CHECK_EQ(result,SQLITE_OK);
        return answer;
    };
    execute("PRAGMA page_size=4096; CREATE TABLE native_control(broken TEXT);");
    bool rejected = false;
    try { State incompatible(dir); } catch (const std::runtime_error&) { rejected = true; }
    CHECK(rejected);
    CHECK_EQ(execute("SELECT count(*) FROM sqlite_master WHERE name='items'"),std::string("0"));
    execute("DROP TABLE native_control;");
    {
        State state(dir);
        state.control_set("example","id","one");
        state.control_set("example","id","one");
        state.control_set("example","id","two");
    }
    CHECK_EQ(execute("PRAGMA page_size"),std::string("4096"));
    CHECK_EQ(execute("PRAGMA integrity_check"),std::string("ok"));
    CHECK_EQ(State(dir).control_get("example","id").value(),std::string("two"));
}

TEST(reader_layout_preflight_reads_old_post_and_video_queues_without_changing_the_file) {
    const auto dir = temp_dir();
    const auto path = dir + "/watch-state.sqlite3";
    sqlite3* raw = nullptr;
    CHECK_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const char* prior = R"SQL(
        CREATE TABLE native_naver_leads(id INTEGER PRIMARY KEY, scope TEXT, key TEXT, payload TEXT, attempts INTEGER);
        INSERT INTO native_naver_leads VALUES(1,'space','key','{}',2);
        CREATE TABLE native_youtube_visits(scope TEXT, video TEXT, due REAL, payload TEXT, PRIMARY KEY(scope,video));
        INSERT INTO native_youtube_visits VALUES('space','video',12.5,'{"remaining":2}');
    )SQL";
    CHECK_EQ(sqlite3_exec(raw, prior, nullptr, nullptr, nullptr), SQLITE_OK);
    db.reset();
    const auto before = read_file(path);
    {
        State state(dir, false, true);
        auto pending = state.owner_post_leads("space", 4);
        CHECK_EQ(pending.size(), 1u);
        CHECK_EQ(pending.front().first, std::string("key"));
        CHECK_EQ(state.youtube_visit("space", "video"), std::string(R"({"remaining":2})"));
        CHECK_THROWS(state.finish_owner_post_lead("space", "key"));
    }
    CHECK_EQ(read_file(path), before);
    State upgraded(dir);
    CHECK_EQ(upgraded.owner_post_leads("space", 4).size(), 1u);
    CHECK_EQ(upgraded.youtube_visit("space", "video"), std::string(R"({"remaining":2})"));
}

TEST(state_group_commits_are_bounded_and_isolate_local_refusals) {
    const auto dir = temp_dir();
    State state(dir);
    State observer(dir, false, true);
    std::array<int, 17> results{};
    std::vector<std::jthread> writers;
    state.transaction([&] {
        for (size_t i = 0; i < results.size(); ++i) {
            writers.emplace_back([&, i] {
                auto id = std::to_string(i);
                try {
                    state.grouped_write([&] {
                        state.control_set("batch", id, "ready");
                        if (i % 5 == 1) throw std::invalid_argument("local refusal");
                        state.grouped_write([&] { state.control_set("paired", id, "both"); });
                    });
                    if (observer.control_get("batch", id) == "ready" &&
                        observer.control_get("paired", id) == "both") results[i] = 1;
                } catch (const std::invalid_argument&) {
                    if (!observer.control_get("batch", id) && !observer.control_get("paired", id)) results[i] = -1;
                }
            });
        }
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (state.commit_stats().waiting < 17 && std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
        CHECK_EQ(state.commit_stats().waiting, 17);
        CHECK(!observer.control_get("batch", "0"));
    });
    writers.clear();
    for (size_t i = 0; i < results.size(); ++i) CHECK_EQ(results[i], i % 5 == 1 ? -1 : 1);
    const auto stats = state.commit_stats();
    CHECK_EQ(stats.waiting, 0);
    CHECK_EQ(stats.writes, 13);
    CHECK_EQ(stats.max_group, 8);
    CHECK(stats.commits == 2 || stats.commits == 3);
    state.transaction([&] {
        state.grouped_write([&] { state.control_set("batch", "nested", "new"); });
    }, false);
    CHECK(!observer.control_get("batch", "nested"));
}

TEST(state_group_join_preserves_writer_identity_and_the_outer_boundary) {
    for (const std::string mode : {"success", "refuse_primary", "refuse_peer", "rollback"}) {
        const auto dir = temp_dir();
        State state(dir);
        State observer(dir, false, true);
        if (mode == "rollback") {
            sqlite3* db = nullptr;
            CHECK_EQ(sqlite3_open((dir + "/watch-state.sqlite3").c_str(), &db), SQLITE_OK);
            CHECK_EQ(sqlite3_exec(db,
                "CREATE TRIGGER reject BEFORE INSERT ON native_control WHEN NEW.id='peer'"
                " BEGIN SELECT RAISE(ROLLBACK, 'failed outer write'); END;", nullptr, nullptr, nullptr), SQLITE_OK);
            CHECK_EQ(sqlite3_close(db), SQLITE_OK);
        }
        const auto caller = std::this_thread::get_id();
        std::jthread peer;
        bool accepted = false, joined = false, committed = false;
        try {
            state.write_with_pending([&] {
                CHECK(std::this_thread::get_id() == caller);
                state.control_set("batch", "primary", "stored");
                peer = std::jthread([&] {
                    try {
                        state.grouped_write([&] {
                            joined = std::this_thread::get_id() == caller;
                            state.control_set("batch", "peer", "stored");
                            if (mode == "refuse_peer") throw std::invalid_argument("refused");
                        });
                        accepted = observer.control_get("batch", "peer") == "stored";
                    } catch (const std::exception&) {}
                });
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (!state.commit_stats().waiting && std::chrono::steady_clock::now() < until)
                    std::this_thread::yield();
                CHECK_EQ(state.commit_stats().waiting, 1);
                CHECK(!observer.control_get("batch", "primary"));
                if (mode == "refuse_primary") throw std::invalid_argument("refused");
            });
            committed = true;
        } catch (const std::exception&) {}
        if (peer.joinable()) peer.join();
        CHECK_EQ(joined, mode != "refuse_primary");
        CHECK_EQ(committed, mode == "success" || mode == "refuse_peer");
        CHECK_EQ(accepted, mode == "success" || mode == "refuse_primary");
        CHECK_EQ(committed, observer.control_get("batch", "primary").has_value());
        CHECK_EQ(accepted, observer.control_get("batch", "peer").has_value());
        CHECK_EQ(state.commit_stats().waiting, 0);
    }
}

TEST(state_commits_writers_that_arrive_during_a_peer_update) {
    const auto dir = temp_dir();
    State state(dir);
    State observer(dir, false, true);
    std::jthread peer;
    bool declined = false;
    state.grouped_write([&] {
        state.control_set("late", "leader", "accepted");
        peer = std::jthread([&] {
            try {
                state.grouped_write([&] {
                    state.control_set("late", "peer", "refused");
                    throw std::invalid_argument("refused");
                });
            } catch (const std::invalid_argument&) {
                declined = observer.control_get("late", "leader") == "accepted";
            }
        });
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (state.commit_stats().waiting < 2 && std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
        CHECK_EQ(state.commit_stats().waiting, 2);
        CHECK(!observer.control_get("late", "leader"));
    });
    peer.join();
    CHECK(declined);
    CHECK(!observer.control_get("late", "peer"));
    CHECK_EQ(state.commit_stats().commits, 1);
    CHECK_EQ(state.commit_stats().max_group, 2);
    CHECK_EQ(state.commit_stats().writes, 1);
}

TEST(state_group_rollback_rejects_every_submitter) {
    const auto dir = temp_dir();
    State state(dir);
    sqlite3* db = nullptr;
    CHECK_EQ(sqlite3_open((dir + "/watch-state.sqlite3").c_str(), &db), SQLITE_OK);
    CHECK_EQ(sqlite3_exec(db,
        "CREATE TRIGGER interrupt BEFORE INSERT ON native_control WHEN NEW.id='2'"
        " BEGIN SELECT RAISE(ROLLBACK, 'synthetic outer rollback'); END;", nullptr, nullptr, nullptr), SQLITE_OK);
    CHECK_EQ(sqlite3_close(db), SQLITE_OK);
    std::array<int, 4> refused{};
    std::vector<std::jthread> writers;
    state.transaction([&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (int i = 0; i < 4; ++i) {
            writers.emplace_back([&, i] {
                try {
                    state.grouped_write([&] { state.control_set("items", std::to_string(i), "pending"); });
                } catch (const std::exception&) { refused[i] = 1; }
            });
            while (state.commit_stats().waiting < i + 1 && std::chrono::steady_clock::now() < until)
                std::this_thread::yield();
            CHECK_EQ(state.commit_stats().waiting, i + 1);
        }
    });
    writers.clear();
    for (int i = 0; i < 4; ++i) {
        CHECK_EQ(refused[i], 1);
        CHECK(!state.control_get("items", std::to_string(i)));
    }
    CHECK_EQ(state.commit_stats().commits, 0);
    state.grouped_write([&] { state.control_set("items", "retry", "ok"); });
    CHECK_EQ(state.control_get("items", "retry").value(), std::string("ok"));
}

TEST(a_corrupt_state_database_refuses_during_initialization) {
    const auto dir = temp_dir();
    write_file_atomic(dir + "/watch-state.sqlite3", "not a SQLite database", 0600);
    bool refused = false;
    try {
        State state(dir);
    } catch (const std::runtime_error&) {
        refused = true;
    }
    CHECK(refused);
}

TEST(json_floats_print_as_python_repr) {
    CHECK_EQ(json::python_float(4.0), std::string("4.0"));
    CHECK_EQ(json::python_float(0.1), std::string("0.1"));
    CHECK_EQ(json::python_float(1800.0), std::string("1800.0"));
    CHECK_EQ(json::python_float(1e16), std::string("1e+16"));
    CHECK_EQ(json::python_float(1.5e-05), std::string("1.5e-05"));
    CHECK_EQ(json::python_float(0.0001), std::string("0.0001"));
    CHECK_EQ(json::python_float(123456789.5), std::string("123456789.5"));
    CHECK_EQ(json::python_float(-2.5), std::string("-2.5"));
}

TEST(json_dump_sorts_keys_and_keeps_utf8) {
    json::Value v = json::Value::object();
    v.set("b", 1);
    v.set("a", "日本\n\"q\"\x01");
    json::DumpOptions o;
    o.sort_keys = true;
    CHECK_EQ(json::dump(v, o), std::string("{\"a\":\"日本\\n\\\"q\\\"\\u0001\",\"b\":1}"));
    CHECK_EQ(json::dump(v), std::string("{\"b\":1,\"a\":\"日本\\n\\\"q\\\"\\u0001\"}"));
    json::Value back = json::parse("{\"x\":[1,2.5,true,null,\"\\ud83d\\ude00\"]}");
    CHECK_EQ(back.find("x")->as_array()[4].as_string(), std::string("😀"));
    CHECK(back.find("x")->as_array()[1].as_number() == 2.5);
    CHECK_THROWS(json::parse("{\"x\":1,}"));
}

TEST(json_wire_preserves_escaped_keys_controls_and_supplementary_characters) {
    json::Value row = json::Value::object();
    row.set("trail\t", std::string("ab\0cd", 5));
    row.set("바다", json::Array{"🚢\b\f\\\"line\r\n", ""});
    auto value = json::Value(json::Array{row, true, json::Value::object()});
    const auto wire = R"([{"trail\t":"ab\u0000cd","바다":["🚢\b\f\\\"line\r\n",""]},true,{}])";
    CHECK_EQ(json::dump(value), std::string(wire));
    CHECK(json::parse(wire) == value);
    json::DumpOptions options;
    options.sort_keys = options.ensure_ascii = options.space_after_separator = true;
    const auto ascii =
        R"([{"trail\t": "ab\u0000cd", "\ubc14\ub2e4": ["\ud83d\udea2\b\f\\\"line\r\n", ""]}, true, {}])";
    CHECK_EQ(json::dump(value, options), std::string(ascii));
    CHECK(json::parse(ascii) == value);
    CHECK_EQ(json::quote("🚢", true), std::string(R"("\ud83d\udea2")"));
}

TEST(text_splits_on_python_whitespace) {
    CHECK_EQ(collapse("  a\u3000b\t\nc  "), std::string("a b c"));
    auto lines = py_splitlines("a\r\nb\x1c" "c\u2028d");
    CHECK_EQ(lines.size(), size_t(4));
    CHECK_EQ(py_strip("\u3000x\u3000"), std::string("x"));
    CHECK_EQ(nfkc_lite("令和８年１１月"), std::string("令和8年11月"));
}

TEST(gzip_streaming_output_is_independent_of_write_boundaries) {
    std::string bytes;
    uint32_t sample = 37;
    for (int i = 0; i < 262147; ++i) {
        sample = sample * 1664525u + 1013904223u;
        bytes.push_back(static_cast<char>(sample >> 24));
    }
    for (const auto size : {size_t{0}, size_t{1}, size_t{65536}, bytes.size()}) {
        std::string wire;
        GzipWriter writer([&](auto block) { wire.append(block); });
        for (size_t at = 0; at < size; at += 511)
            writer.append(std::string_view(bytes).substr(at, std::min<size_t>(511, size - at)));
        writer.finish();
        CHECK(wire == gzip_deterministic(bytes.substr(0, size)));
        CHECK_THROWS(writer.append("x"));
        CHECK_THROWS(writer.finish());
    }
    GzipWriter lost([](auto) { throw std::runtime_error("closed"); });
    CHECK_THROWS(lost.finish());
}

TEST(gzip_is_deterministic_and_round_trips) {
    std::string gz = gzip_deterministic("hello\n");
    CHECK_EQ(gz.substr(0, 3), std::string("\x1f\x8b\x08", 3));
    CHECK_EQ(gz.substr(4, 4), std::string("\0\0\0\0", 4));  // mtime 0
    CHECK_EQ(static_cast<int>(static_cast<unsigned char>(gz[9])), 255);  // OS unknown, as Python writes
    CHECK_EQ(gunzip(gz), std::string("hello\n"));
    CHECK_EQ(gzip_deterministic("hello\n"), gz);
    CHECK_EQ(sha256_hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

TEST(utc_iso_matches_python_isoformat) {
    CHECK_EQ(utc_iso(1796000000.0), std::string("2026-11-30T00:53:20Z"));
    CHECK_EQ(utc_iso(1796000000.5), std::string("2026-11-30T00:53:20.500000Z"));
    CHECK_EQ(utc_iso(parse_instant("2026-12-09T18:17:20+09:00").value()), std::string("2026-12-09T09:17:20Z"));
    CHECK(!parse_instant("2026-12-09T18:17:20").has_value());
}

TEST(urls_split_join_and_canonicalize_as_python) {
    CHECK_EQ(canonical_url("HTTPS://Example.ORG:443/a?x=1#f"), std::string("https://example.org/a?x=1"));
    CHECK_EQ(canonical_url("http://example.org:80"), std::string("http://example.org/"));
    CHECK_EQ(canonical_url("https://example.org:8443/p"), std::string("https://example.org:8443/p"));
    CHECK_EQ(url_join("https://forum.fivech.test/fixture/subback.html", "/test/read.cgi/fixture/"),
             std::string("https://forum.fivech.test/test/read.cgi/fixture/"));
    CHECK_EQ(url_join("https://forum.fivech.test/test/read.cgi/fixture/", "1700000001/l50"),
             std::string("https://forum.fivech.test/test/read.cgi/fixture/1700000001/l50"));
    CHECK_EQ(url_join("https://a.org/x/y/z", "../q"), std::string("https://a.org/x/q"));
    CHECK_EQ(url_join("https://a.org/x", "//b.org/p"), std::string("https://b.org/p"));
    CHECK_EQ(url_join("https://a.org/x?y=1", "?z=2"), std::string("https://a.org/x?z=2"));
    CHECK_EQ(url_defrag("https://a.org/x#1"), std::string("https://a.org/x"));
}

TEST(plain_links_fit_in_an_external_item) {
    const std::string host = "https://example.invalid/";
    const std::string maximum = host + std::string(8192 - host.size(), 'a');
    const std::string too_long = maximum + "b";
    CHECK(plain_http_links(too_long + " " + maximum + " " + host) == std::vector<std::string>({maximum, host}));
}

TEST(regex_reads_python_patterns) {
    Regex re("/bbs/(?P<id>FixtureBoard/M\\.\\d+\\.A\\.[0-9A-F]{3})\\.html$");
    auto m = re.search("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html");
    CHECK(m.has_value());
    CHECK_EQ(m->named("id").value_or(""), std::string("FixtureBoard/M.1798000000.A.ABC"));
    CHECK(Regex("a\\Z").search("xa").has_value());
    CHECK(!Regex("a\\Z").search("xa\n").has_value());  // Python's \Z is the absolute end
    CHECK_EQ(Regex("\\b(?:\\d{1,3}\\.){3}\\d{1,3}\\b").sub("[ip]", "from 1.2.3.4 (TW)"), std::string("from [ip] (TW)"));
    CHECK_EQ(Regex("(\\w+)@(\\w+)").sub("\\2 at \\1", "me@host"), std::string("host at me"));
    CHECK_THROWS(Regex("(unclosed"));
}

TEST(cron_fires_like_the_python_schedule) {
    double t = parse_instant("2026-12-09T09:23:20Z").value();
    Cron c = Cron::parse("*/10 * * * *");
    CHECK_EQ(utc_iso(c.next_after(t)), std::string("2026-12-09T09:30:00Z"));
    Cron daily = Cron::parse("30 6 * * *");
    CHECK_EQ(utc_iso(daily.next_after(t, "Asia/Tokyo")), std::string("2026-12-09T21:30:00Z"));
    CHECK_THROWS(Cron::parse("61 * * * *"));
    CHECK_THROWS(Cron::parse("* * * *"));
}

TEST(spec_digest_is_the_python_digest) {
    Spec s = load_spec_file(kFix + "/ptt_v1.toml");
    CHECK_EQ(s.digest, std::string("286dfd5d1cc13f8eccc412cc4028b4bf8bb85cf6ac6e2be63c9ad5257f1235e8"));  // Python
    CHECK_EQ(s.sites.size(), size_t(1));
    CHECK(!s.sites[0].conversation.has_value());
    Spec v2 = load_spec_file(kFix + "/fivech_v2.toml");
    CHECK(v2.sites[0].conversation.has_value());
    CHECK_EQ(v2.sites[0].conversation->dialect, std::string("5ch"));
    CHECK_EQ(v2.sites[0].conversation->max_posts, 1000);
}

TEST(spec_refuses_what_the_python_core_refuses) {
    std::string base = read_file(kFix + "/ptt_v1.toml");
    load_spec_toml(base);
    CHECK_THROWS(load_spec_toml(base + "\nunknown_field = 1\n"));
    CHECK_THROWS(load_spec_toml(replace_all(base, "cookie_reason = \"PTT's own age gate for FixtureBoard (a click-through, not a bot check)\"", "")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "[3600, 21600]", "[3600, 600]")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "follow = ['^https://forum\\.ptt\\.test/bbs/FixtureBoard/M\\.\\d+\\.A\\.[0-9A-F]{3}\\.html$']", "")));
    CHECK_THROWS(load_spec_toml(base + "[sites.conversation]\ndialect = \"ptt\"\n"));  // a /2 field under /1
    CHECK_THROWS(load_spec_toml(replace_all(base, "(?P<id>", "(?P<key>")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "\"*/10 * * * *\"", "\"*/10 * * *\"")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "Asia/Taipei", "Asia/Nowhere")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "hourly_cap = 600", "hourly_cap = 0")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "#main-content", "#main-content[")));
    CHECK_THROWS(load_spec_toml(replace_all(base, "min_delay_seconds = 3.0", "min_delay_seconds = 8.0")));
}

TEST(publisher_extraction_profiles_pin_effective_rules) {
    const std::string recipe = R"toml(
schema = "ghimera.watch/2"
watch_id = "publisher"
title = "Synthetic news"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true

[publisher_extraction_profiles.shared]
title = ["h1"]
body = ["article"]
drop = [".promotion"]
language = "en"

[[sites]]
site_id = "first"
hosts = ["first.test"]
seeds = [{kind = "item", url = "https://first.test/story"}]
publisher_extraction_profile = "shared"

[[sites]]
site_id = "second"
hosts = ["second.test"]
seeds = [{kind = "item", url = "https://second.test/story"}]
publisher_extraction_profile = "shared"
[sites.extraction]
body = [".story"]
drop = []
language = "id"
)toml";
    const auto spec = load_spec_toml(recipe);
    CHECK(spec.sites[0].extraction.body == std::vector<std::string>{"article"});
    CHECK(spec.sites[0].extraction.drop == std::vector<std::string>{".promotion"});
    CHECK(spec.sites[1].extraction.title == std::vector<std::string>{"h1"});
    CHECK(spec.sites[1].extraction.body == std::vector<std::string>{".story"});
    CHECK(spec.sites[1].extraction.drop.empty());
    CHECK_EQ(spec.sites[1].extraction.language, std::string("id"));
    CHECK(spec.sites[1].explicit_publisher_extraction_fields ==
          std::vector<std::string>({"body", "drop", "language", "title"}));
    CHECK(!spec.canonical_value.has("publisher_extraction_profiles"));
    CHECK(!spec.canonical_value.find("sites")->as_array()[0].has("publisher_extraction_profile"));
    CHECK_EQ(spec_from_value(spec.canonical_value).digest, spec.digest);

    auto explicit_recipe = toml_to_json(recipe);
    explicit_recipe.erase("publisher_extraction_profiles");
    auto& sites = explicit_recipe.find("sites")->as_array();
    sites[0].erase("publisher_extraction_profile");
    sites[0].set("extraction", json::parse(R"({"body":["article"],"title":["h1"],"drop":[".promotion"],"language":"en"})"));
    sites[1].erase("publisher_extraction_profile");
    sites[1].find("extraction")->set("title", json::parse(R"(["h1"])"));
    CHECK_EQ(spec_from_value(explicit_recipe).digest, spec.digest);

    CHECK_THROWS(load_spec_toml(replace_all(recipe, "= \"shared\"", "= \"missing\"")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "title = [\"h1\"]", "host = \"other.test\"")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "title = [\"h1\"]", "title = [\"h1[\"]")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "publisher_articles = true", "publisher_articles = false")));
}

TEST(publisher_comment_profiles_pin_layout_without_site_access_settings) {
    const std::string recipe = R"toml(
schema = "ghimera.watch/2"
watch_id = "publisher"
title = "Synthetic news"
record_source = "web_news"
schedule = "0 0 1 1 *"
publisher_articles = true

[publisher_comment_profiles.shared]
row = ".comment"
id_attribute = "data-id"
body = ".message"
[publisher_comment_profiles.shared.json]
rows = "result.posts"
id = "id"
body = "message"

[[sites]]
site_id = "first"
hosts = ["first.test"]
seeds = [{kind = "item", url = "https://first.test/story"}]
publisher_comment_profile = "shared"
[sites.publisher_comments]
next = ".comment-entry"
page_pattern = '^https://comments\.first\.test/thread'
[sites.publisher_comments.json]
host = "comments.first.test"
terms_decision = "first-comments"

[[sites]]
site_id = "second"
hosts = ["second.test"]
seeds = [{kind = "item", url = "https://second.test/story"}]
publisher_comment_profile = "shared"
[sites.publisher_comments]
body = ".message-text"
next = ".discussion"
page_pattern = '^https://second\.test/comments'
items_per_run = 10
[sites.publisher_comments.json]
body = "content.text"
)toml";
    const auto spec = load_spec_toml(recipe);
    const auto& first = *spec.sites[0].publisher_comments;
    const auto& second = *spec.sites[1].publisher_comments;
    CHECK_EQ(first.row, second.row);
    CHECK_EQ(first.body, std::string(".message"));
    CHECK_EQ(second.body, std::string(".message-text"));
    CHECK_EQ(first.json->rows, second.json->rows);
    CHECK_EQ(first.json->body, std::string("message"));
    CHECK_EQ(second.json->body, std::string("content.text"));
    CHECK_EQ(first.json->host, std::string("comments.first.test"));
    CHECK_EQ(first.json->terms_decision, std::string("first-comments"));
    CHECK(second.json->host.empty());
    CHECK(second.json->terms_decision.empty());
    CHECK_EQ(second.items_per_run, 10);
    CHECK(!spec.canonical_value.has("publisher_comment_profiles"));
    const auto& sites = spec.canonical_value.find("sites")->as_array();
    CHECK(!sites[0].has("publisher_comment_profile"));
    CHECK(!sites[1].has("publisher_comment_profile"));
    CHECK_EQ(spec_from_value(spec.canonical_value).digest, spec.digest);

    CHECK_THROWS(load_spec_toml(replace_all(recipe, "= \"shared\"", "= \"missing\"")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "body = \"message\"", "body = \"message\"\nhost = \"shared.test\"")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "body = \"message\"", "body = \"message\"\nterms_decision = \"shared\"")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "row = \".comment\"", "row = \".comment[\"")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "next = \".discussion\"", "")));
}

TEST(dates_read_as_publishers_write_them) {
    CHECK_EQ(parse_date("2026-12-09T18:17:20.52+09:00", "Asia/Tokyo")->iso, std::string("2026-12-09T18:17:20+09:00"));
    CHECK_EQ(parse_date("Thu Dec 31 23:50:00 2026", "Asia/Taipei")->iso, std::string("2026-12-31T23:50:00+08:00"));
    CHECK_EQ(parse_date("中華民國115年11月6日", "Asia/Taipei")->iso, std::string("2026-11-06T00:00:00+08:00"));
    CHECK_EQ(parse_date("令和８年１１月５日", "Asia/Tokyo")->iso, std::string("2026-11-05T00:00:00+09:00"));
    CHECK_EQ(parse_date("115.11.07", "Asia/Taipei")->precision, std::string("day"));
    CHECK_EQ(parse_date("Wed, 09 Dec 2026 09:50:30 GMT")->iso, std::string("2026-12-09T09:50:30+00:00"));
    CHECK(!parse_date("2026-02-30").has_value());
    CHECK(!parse_date("1850-01-01").has_value());
    CHECK_EQ(date_in_url("https://x.org/2026/12/09/a.html")->iso, std::string("2026-12-09T00:00:00+00:00"));
}

TEST(publisher_local_timestamp_requires_a_selected_page_field) {
    Site site;
    site.extraction.timezone = "Asia/Tokyo";
    const auto read = [&](const std::string& when) {
        return extract_publisher_page("<time class='posted' datetime='" + when + "'></time>",
                                      "text/html", "https://article.example.test/story", "",
                                      "2026-11-30", site).article.published;
    };
    CHECK(!publisher_date("2026-12-01T00:10:00").has_value());
    CHECK_EQ(read("2026-12-01T00:10:00")->iso, std::string("2026-11-30"));
    site.extraction.published = {".posted"};
    const auto selected = read("2026-12-01T00:10:00.125");
    CHECK_EQ(selected->iso, std::string("2026-12-01T00:10:00.125000+09:00"));
    CHECK_EQ(selected->raw, std::string("2026-12-01T00:10:00.125"));
    CHECK_EQ(read("2026-12-01T00:10:00+05:30")->iso, std::string("2026-12-01T00:10:00+05:30"));
    CHECK_EQ(read("2026-12-01")->iso, std::string("2026-12-01"));
    CHECK_EQ(read("2026-12-01T25:10:00")->iso, std::string("2026-11-30"));
}

TEST(publisher_patterns_read_the_article_byline_and_local_date) {
    Site site;
    auto& extraction = site.extraction;
    extraction.body = {".story"};
    extraction.drop = {".promo"};
    extraction.min_body_chars = 1;
    extraction.timezone = "Asia/Tokyo";
    extraction.author_pattern = "By (?P<author>[A-Z ]+)";
    extraction.published_pattern = "令和[0-9]+年[0-9]+月[0-9]+日";
    auto& comments = site.publisher_comments.emplace();
    comments.row = ".comment";
    comments.id_attribute = "data-id";
    comments.body = ".message";
    const std::string page =
        "<meta name='author' content='Site Desk'>"
        "<header class='promo'>By PROMOTION 令和7年1月1日</header>"
        "<header>By REAL REPORTER 令和8年12月1日</header>"
        "<section class='story'><div class='comment' data-id='1'>"
        "<p class='message'>By COMMENTER 令和8年12月4日</p></div>"
        "<p>Article body <a href='/source#table'>Source</a></p>"
        "<p class='editor'>Named Reporter</p></section>";
    const auto extract = [&](const std::string& metadata) {
        return extract_publisher_page(metadata + page, "text/html", "https://article.example.test/story",
                                      "", "2026-11-30", site).article;
    };
    auto selected = extract("");
    CHECK_EQ(selected.author, std::string("REAL REPORTER"));
    CHECK_EQ(selected.published->iso, std::string("2026-12-01"));
    CHECK(selected.links == std::vector<std::string>{"https://article.example.test/source#table"});
    CHECK(selected.body.find("REAL REPORTER") == std::string::npos);

    extraction.author = {".editor"};
    selected = extract("<meta property='article:published_time' content='2026-11-30T19:00:00+08:00'>");
    CHECK_EQ(selected.author, std::string("Named Reporter"));
    CHECK_EQ(selected.published->iso, std::string("2026-11-30T19:00:00+08:00"));

    extraction.author = {};
    extraction.author_pattern = "Credit (?P<author>[^\\n]+)";
    extraction.published_pattern = "missing timestamp";
    selected = extract("");
    CHECK_EQ(selected.author, std::string("Site Desk"));
    CHECK_EQ(selected.published->iso, std::string("2026-11-30"));
}

TEST(robots_longest_match_allow_wins_and_content_signal) {
    std::string txt = "User-agent: *\nContent-Signal: search=yes,ai-train=no\nDisallow: /private\nAllow: /private/ok\n"
                      "\nUser-agent: ghimera\nDisallow: /g$\n";
    RobotsRules any = RobotsRules::parse(txt, "other");
    CHECK(!any.allowed("https://a.org/private/x"));
    CHECK(any.allowed("https://a.org/private/ok/1"));
    CHECK(any.allowed("https://a.org/robots.txt"));
    CHECK_EQ(any.content_signal(), std::string("search=yes,ai-train=no"));
    RobotsRules me = RobotsRules::parse(txt, "ghimera");
    CHECK(me.allowed("https://a.org/private/x"));  // its own group, not *
    CHECK(!me.allowed("https://a.org/g"));
    CHECK(me.allowed("https://a.org/g/h"));
    CHECK(!RobotsRules::deny_all().allowed("https://a.org/"));
    CHECK(RobotsRules::parse("User-agent: *\nDisallow:\n").allowed("https://a.org/x"));
    CHECK(RobotsRules::parse("User-agent: *\nDisallow: /a\nAllow: /a\n").allowed("https://a.org/a/b"));  // allow wins a tie
    CHECK(!RobotsRules::parse("User-agent: *\nDisallow: /*.pdf$\n").allowed("https://a.org/a/b.pdf"));
    CHECK(RobotsRules::parse("User-agent: *\nDisallow: /*.pdf$\n").allowed("https://a.org/a/b.pdf?x=1"));
}

TEST(decisions_gate_every_fetch) {
    Decisions d;
    d.load_file(kFix + "/decisions.toml");
    Gate g = d.gate("forum_web", "forum.fivech.test");
    CHECK(g.ok);
    CHECK(g.robots_override);  // default robots under the recorded owner decision: rude mode
    CHECK_EQ(g.override_label, std::string("robots_override:2026-11-07-watch-rude-mode:owner"));
    Gate p = d.gate("ptt", "forum.ptt.test");
    CHECK(p.ok && !p.robots_override);  // an explicit "obey" wins over rude mode
    CHECK_EQ(d.gate("ptt", "news.example.org").code, std::string("terms_undecided"));
    CHECK_EQ(d.gate("forum_web", "blocked.example.org").code, std::string("terms_refused"));
    CHECK_EQ(d.gate("forum_web", "forum.fivech.test", "test.ptt").code, std::string("terms_undecided"));
    CHECK_EQ(d.gate("calendar", "forum.fivech.test").code, std::string("terms_undecided"));
    CHECK(!d.gate("forum_web", "fivech.test.evil.org").ok);
    Decisions bad;
    CHECK_THROWS(bad.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid=\"x\"\nsources=[\"a\"]\nhosts=[\"h.org\"]\ndecision=\"maybe\"\n"));
}

TEST(api_quota_shares_reservations_and_resets_at_the_local_midnight) {
    const auto dir = temp_dir();
    State state(dir + "/state", true);
    ApiRecipe api;
    api.quota_scope = "project";
    api.quota_timezone = "America/Los_Angeles";
    api.daily_units = 4;
    api.reserve_units = 1;
    api.request_units = 2;
    api.quota_error_path = "error.errors[].reason";
    api.quota_errors = {"quotaExceeded"};
    const double before = parse_instant("2026-03-09T06:59:59Z").value();
    const double after = parse_instant("2026-03-09T07:00:00Z").value();
    CHECK(reserve_api_units(state, api, before));
    CHECK(!reserve_api_units(state, api, before));
    auto priority = api;
    priority.reserve_units = 0;
    CHECK(reserve_api_units(state, priority, before));
    CHECK(!reserve_api_units(state, priority, before));
    CHECK(reserve_api_units(state, api, after));
    const auto refusal = R"({"error":{"errors":[{"reason":"quotaExceeded"}]}})";
    CHECK(hold_exhausted_api(state, api, 403, refusal, after));
    State reopened(dir + "/state");
    CHECK(!reserve_api_units(reopened, priority, after));
    priority.quota_scope = "another-project";
    CHECK(reserve_api_units(reopened, priority, after));
}

TEST(publisher_comment_entry_update_preserves_an_unchanged_frontier) {
    State state(temp_dir() + "/state", true);
    const std::string scope = "paper:main", article = "https://paper.test/story";
    const auto entry = json::parse(R"({
        "root":"https://paper.test/story","revision":"fixture","entry":"https://paper.test/comments",
        "next":"https://paper.test/comments","visited":[]
    })");
    CHECK(state.queue_publisher_comment_page(scope, article, entry, 100).admitted);

    auto legacy = entry;
    legacy.erase("entry");
    legacy.set("next", "https://paper.test/comments/2");
    legacy.find("visited")->push(sha256_hex(entry.str("entry")));
    state.save_publisher_comment_page(scope, article, json::dump(legacy), 200);
    CHECK(state.queue_publisher_comment_page(scope, article, entry, 101).replaced_page.empty());
    CHECK(state.due_publisher_comment_pages(scope, 199, 1).empty());
    const auto saved = json::parse(state.due_publisher_comment_pages(scope, 200, 1).at(0).progress);
    CHECK_EQ(saved.str("entry"), entry.str("entry"));
    CHECK_EQ(saved.str("next"), legacy.str("next"));

    CHECK(state.queue_publisher_comment_page(scope, article, entry, 102).replaced_page.empty());
    CHECK(state.due_publisher_comment_pages(scope, 199, 1).empty());
    auto replacement = entry;
    replacement.set("entry", "https://paper.test/new-comments");
    replacement.set("next", replacement.str("entry"));
    CHECK(state.queue_publisher_comment_page(scope, article, replacement, 103).replaced_page.empty());
    CHECK(state.due_publisher_comment_pages(scope, 199, 1).empty());
    const auto ready = json::parse(state.due_publisher_comment_pages(scope, 200, 1).at(0).progress);
    CHECK_EQ(ready.str("next"), legacy.str("next"));
    CHECK_EQ(ready.str("replacement_entry"), replacement.str("entry"));

    CHECK(state.queue_publisher_comment_page(scope, article, entry, 104).replaced_page.empty());
    const auto reverted = json::parse(state.due_publisher_comment_pages(scope, 200, 1).at(0).progress);
    CHECK(!reverted.has("replacement_entry"));

    replacement.set("revision", "new-mapping");
    CHECK_EQ(state.queue_publisher_comment_page(scope, article, replacement, 105).replaced_page,
             legacy.str("next"));
    const auto remapped = json::parse(state.due_publisher_comment_pages(scope, 105, 1).at(0).progress);
    CHECK_EQ(remapped.str("next"), replacement.str("entry"));
    CHECK(remapped.find("visited")->as_array().empty());
}

TEST(retained_publisher_comment_scans_have_independent_due_times) {
    const auto directory = temp_dir() + "/state";
    const std::string scope = "paper:main", article = "https://paper.test/story";
    State state(directory, true);
    const auto active = json::parse(R"({"root":"https://paper.test/story","entry":"https://paper.test/current",
                                      "next":"https://paper.test/current","visited":[]})");
    CHECK(state.queue_publisher_comment_page(scope, article, active, 100).admitted);
    const auto first = state.retain_publisher_comment_page(scope, article, R"({"next":"https://paper.test/first"})", 80);
    const auto second = state.retain_publisher_comment_page(scope, article, R"({"next":"https://paper.test/second"})", 90);
    CHECK(first > 0 && second > 0 && first != second);

    State reopened(directory);
    auto ready = reopened.due_publisher_comment_pages(scope, 100, 3);
    CHECK_EQ(ready.size(), size_t{3});
    CHECK_EQ(ready.at(0).retained_id, first);
    CHECK_EQ(ready.at(1).retained_id, second);
    CHECK_EQ(ready.at(2).retained_id, 0);
    reopened.save_publisher_comment_page(scope, article, ready.at(0).progress, 110, first);
    reopened.finish_publisher_comment_pages(scope, article, second);
    ready = reopened.due_publisher_comment_pages(scope, 100, 3);
    CHECK_EQ(ready.size(), size_t{1});
    CHECK_EQ(ready.at(0).retained_id, 0);
    CHECK_EQ(reopened.due_publisher_comment_pages(scope, 110, 2).at(1).retained_id, first);
}

TEST(pace_commits_debits_and_starts_together_before_network) {
    const auto dir = temp_dir();
    State state(dir);
    State observer(dir, false, true);
    double now = 10000;
    Pacer pacer(state, 2, [&] { return now; }, [&](double s) { now += s; }, 7);
    Pace pace;
    const auto allow = [&] {
        state.transaction([&] { state.control_set("mission_requests", "test", "1"); });
        CHECK(!observer.control_get("mission_requests", "test"));
    };
    CHECK_THROWS(Pacer::Slot refused(pacer, "feed.example", pace, {}, [&] {
        allow();
        throw HostUnavailable("feed.example", "acquisition_stopped");
    }));
    CHECK(!state.control_get("mission_requests", "test"));
    CHECK_EQ(state.requests_since("feed.example", 0), 0);
    {
        Pacer::Slot admitted(pacer, "feed.example", pace, {}, allow);
        CHECK_EQ(observer.control_get("mission_requests", "test").value(), std::string("1"));
        CHECK_EQ(observer.requests_since("feed.example", 0), 1);
    }
    now += 7201;
    Pacer::Slot later(pacer, "independent.example", pace);
    CHECK_EQ(observer.requests_since("feed.example", 0), 0);
}

TEST(pace_caps_cools_persists_and_defers) {
    std::string dir = temp_dir();
    double clock = 1000.0;
    std::vector<double> slept;
    {
        State state(dir + "/s", true);
        Pacer pacer(state, 2, [&] { return clock; }, [&](double s) { slept.push_back(s); clock += s; }, 7, 300.0);
        Pace pace;
        pace.min_delay = 2;
        pace.max_delay = 3;
        pace.hourly_cap = 2;
        { Pacer::Slot a(pacer, "h.org", pace); }
        { Pacer::Slot b(pacer, "h.org", pace); }  // waits the jittered gap
        CHECK_EQ(slept.size(), size_t(1));
        CHECK(slept[0] >= 2.0 && slept[0] <= 3.0);
        CHECK_THROWS(Pacer::Slot c(pacer, "h.org", pace));  // hourly cap
        { Pacer::Slot other(pacer, "other.org", pace); }   // another host is not held by h.org
        CHECK_EQ(slept.size(), size_t(1));
        CHECK(pacer.throttled("t.org", pace, 0, "120") == 120.0);  // Retry-After longer than the backoff
        CHECK(pacer.throttled("t2.org", pace, 1, "") == 120.0);    // backoff doubles per attempt
        CHECK(pacer.throttled("t3.org", pace, 0, "5") == 60.0);     // never shortens the backoff
        CHECK(pacer.throttled("u.org", pace, 0, "4000") == 4000.0);
    }
    {
        State state(dir + "/s", false);  // a restart: the Retry-After deadline survived
        Pacer pacer(state, 2, [&] { return clock; }, [&](double s) { clock += s; }, 7, 300.0);
        Pace pace;
        pace.hourly_cap = 100;
        bool deferred = false;
        try {
            Pacer::Slot s(pacer, "u.org", pace);
        } catch (const HostUnavailable& e) {
            deferred = starts_with(e.reason(), "deferred");
        }
        CHECK(deferred);
        pacer.blocked("b.org", pace, "http_403", 403);
        CHECK_EQ(pacer.available("b.org"), std::string("http_403"));
        CHECK_THROWS(Pacer::Slot blocked(pacer, "b.org", pace));
    }
    double base = parse_instant("2026-12-09T10:00:00Z").value();
    CHECK(retry_after_seconds("Wed, 09 Dec 2026 10:00:00 GMT", base - 1400) == 1400.0);
    CHECK(retry_after_seconds("soon", 0) < 0);
    CHECK(retry_after_seconds("30", 0) == 30.0);
}

TEST(publisher_scope_refresh_preserves_reachable_sitemaps_and_pending_articles) {
    State state(temp_dir(), true);
    const std::string watch = "news", site = "paper", base = "https://paper.test/";
    const auto kept_root = base + "kept.xml", old_root = base + "old.xml";
    const auto kept_child = base + "kept-child.xml", old_child = base + "old-child.xml";
    const auto article = base + "article", retired = base + "retired";
    const auto pass = state.begin_publisher_sitemaps(watch, site, {kept_root, old_root});
    state.finish_publisher_sitemap(watch, site, pass, {kept_root, "etag", "date", json::dump(json::Array{kept_child})},
                                   {kept_child}, {{article, "Title", "2026-12-11"}});
    state.finish_publisher_sitemap(watch, site, pass, {old_root, "etag", "date", json::dump(json::Array{old_child})},
                                   {old_child}, {{retired, "Retired", ""}});
    const auto page = "publisher:news:paper " + base + "feed";
    const auto other_page = "publisher:news:paper-other " + base + "feed";
    state.save_page(page, "etag", "date", "hash", 1);
    state.save_page(other_page, "etag", "date", "hash", 1);
    state.transaction([&] {
        state.reconcile_publisher_scope(watch, site, {kept_root}, [](const auto&) { return true; },
                                         [&](const auto& url) { return url == article; });
        state.refresh_discovery(watch, site, true);
    });

    CHECK(state.pending_publisher_sitemaps(watch, site) == std::vector<std::string>{kept_child});
    const auto pending = state.publisher_leads(watch, site, 2);
    CHECK((pending == std::vector<State::PublisherLead>{{article, "Title", "2026-12-11"}}));
    CHECK(!state.page(page));
    CHECK(state.page(other_page));
    state.finish_publisher_sitemap(watch, site, pass, {kept_child, "", "", "[]"}, {}, {});
    const auto next = state.begin_publisher_sitemaps(watch, site, {kept_root});
    const auto root = state.next_publisher_sitemap(watch, site, next).value();
    CHECK_EQ(root.url, kept_root);
    CHECK(root.etag.empty() && root.last_modified.empty());
    CHECK_EQ(root.children, json::dump(json::Array{kept_child}));
}

json::Value valid_item() {
    json::Value it = json::Value::object();
    it.set("schema", item_schema());
    it.set("record_source", "forum_web");
    it.set("item_id", "forum_web.fivech.x");
    it.set("version", 1);
    it.set("url", "https://forum.fivech.test/test/read.cgi/fixture/1700000001/");
    it.set("title", "t");
    it.set("text", "x");
    it.set("language", "ja");
    it.set("published_at", "2026-12-09T18:17:20+09:00");
    json::Value p = json::Value::object();
    p.set("collector", "ghimera-native");
    p.set("version", "0.6.0");
    p.set("fetched_at", "2026-12-09T09:19:05Z");
    p.set("user_agent", "impersonate:chrome145");
    p.set("rate", 0.5);
    p.set("robots", "robots_override:2026-11-07-watch-rude-mode:owner");
    p.set("terms_decision_id", "test.5ch");
    it.set("provenance", p);
    it.set("provider_record", json::Value::object());
    return it;
}

bool refused_with(const json::Value& v, const std::string& code) {
    try {
        check_item(v);
    } catch (const ItemRefused& e) {
        return e.code() == code;
    }
    return false;
}

TEST(items_are_checked_strictly) {
    json::Value ok = valid_item();
    check_item(ok);
    json::Value a = ok;
    a.set("surprise", 1);
    CHECK(refused_with(a, "unknown_field"));
    json::Value b = ok;
    b.find("provenance")->erase("terms_decision_id");
    CHECK(refused_with(b, "missing_field"));
    json::Value c = ok;
    c.find("provenance")->set("robots", "robots_override:x:Owner Person");
    CHECK(refused_with(c, "invalid_item"));
    json::Value d = ok;
    d.set("text", "");
    d.set("title", "");
    d.set("url", "");
    CHECK(refused_with(d, "empty_item"));
    json::Value e = ok;
    json::Value author = json::Value::object();
    author.set("id", "abc");
    e.set("author", author);
    CHECK(refused_with(e, "missing_field"));  // an account id names its site (author.scope)
    json::Value f = ok;
    f.set("schema", "ghimera.external-item/1");
    CHECK(refused_with(f, "wrong_schema"));
    json::Value g = ok;
    g.set("record_source", "nowhere");
    CHECK(refused_with(g, "invalid_item"));
    json::Value h = ok;
    h.find("provenance")->set("user_agent", "bot (me@example.org)");
    CHECK(refused_with(h, "invalid_item"));
    json::Value k = ok;
    k.find("provenance")->set("fetched_at", "2026-12-09T09:19:05");
    CHECK(refused_with(k, "invalid_item"));
    json::Value m = ok;
    json::Value refs = json::Value::array();
    json::Value r0 = json::Value::object();
    r0.set("ordinal", 0);
    r0.set("kind", "image");
    r0.set("kind_index", 0);
    r0.set("url", "https://i.imgur.com/a.jpg");
    r0.set("outcome", "stored");
    r0.set("sha256", sha256_hex("x"));
    refs.push(r0);
    m.set("media_refs", refs);
    check_item(m);
    json::Value m2 = m;
    m2.find("media_refs")->as_array()[0].set("outcome", "withheld_person");
    CHECK(refused_with(m2, "invalid_item"));  // a withheld position keeps neither hash nor URL
    json::Value m3 = m;
    m3.find("media_refs")->as_array()[0].set("outcome", "maybe");
    CHECK(refused_with(m3, "invalid_item"));
    std::string line = item_line(ok);
    CHECK(starts_with(line, "{\"schema\":\"ghimera.external-item/2\",\"record_source\":\"forum_web\",\"item_id\""));
}

TEST(html_selectors_text_barriers_and_feeds) {
    CHECK_EQ(check_selector("div.post > span.x, #main-content"), std::string(""));
    CHECK(!check_selector("div[").empty());
    CHECK(!check_selector("xpath://div[").empty());
    HtmlDoc doc("<html><body><div class='a b'><p>one <b>two</b></p><script>no</script><p>three</p></div>"
                "<ul><li>x</li><li class='last'>y</li></ul><a href='/rel#f'>L</a></body></html>");
    CHECK_EQ(doc.read({"div.b"}), std::string("one two\nthree"));
    CHECK_EQ(doc.read({"li:last-child"}), std::string("y"));
    CHECK_EQ(doc.read({"ul > li.last"}), std::string("y"));
    CHECK_EQ(doc.read({"xpath://li[1]/text()"}), std::string("x"));
    auto links = anchors(doc, "https://a.org/dir/page");
    CHECK_EQ(links.size(), size_t(1));
    CHECK_EQ(links[0].first, std::string("https://a.org/rel"));
    CHECK_EQ(html_barrier("text/html", "<div class=\"cf-turnstile\"></div>"), std::string("challenge_not_solved"));
    CHECK_EQ(html_barrier("text/plain", "cf-turnstile"), std::string(""));
    // Naver's ordinary page settings name an address that ends in a marker.
    CHECK_EQ(html_barrier("text/html", "<script>{\"url\":\"/api/refresh-captcha\"}</script>"), std::string(""));
    CHECK_EQ(html_barrier("text/html", "<a href='/refresh-captcha'></a><div class=\"h-captcha\"></div>"),
             std::string("challenge_not_solved"));
    CHECK_EQ(html_barrier("text/html", "h-captcha"), std::string("challenge_not_solved"));
    const std::string example = "<article><h1>Verification tutorial</h1>"
        "<pre><code>cf-turnstile\ng-recaptcha\nverify you are human</code></pre></article>";
    CHECK_EQ(html_barrier("text/html", example), std::string(""));
    CHECK_EQ(html_barrier("text/html", example + "<div class='h-captcha'></div>"),
             std::string("challenge_not_solved"));
    CHECK_EQ(html_barrier("text/html", example + std::string(200000, ' ') + "<div class='h-captcha'></div>"),
             std::string("challenge_not_solved"));
    CHECK_EQ(html_barrier("text/html", "<article><pre><span class='cf-turnstile'></span></pre></article>"),
             std::string("challenge_not_solved"));
    CHECK_EQ(html_barrier("text/html", "<article><pre><script>load('g-recaptcha')</script></pre></article>"),
             std::string("challenge_not_solved"));
    auto feed = feed_entries("<?xml version=\"1.0\"?><rss><channel><item><title><![CDATA[T1]]></title><link>https://a.org/1</link>"
                             "<pubDate>Wed, 09 Dec 2026 09:50:30 GMT</pubDate></item></channel></rss>");
    CHECK_EQ(feed.size(), size_t(1));
    CHECK_EQ(std::get<1>(feed[0]), std::string("T1"));
    CHECK_THROWS(feed_entries("<!DOCTYPE x [<!ENTITY e \"boom\">]><rss/>"));
    auto atom = feed_entries("<feed xmlns=\"http://www.w3.org/2005/Atom\"><entry><title>A</title><link rel=\"alternate\" "
                             "href=\"https://forum.ptt.test/bbs/X/M.1.A.ABC.html\"/><published>2026-12-09T00:00:00Z</published></entry></feed>");
    CHECK_EQ(std::get<0>(atom.at(0)), std::string("https://forum.ptt.test/bbs/X/M.1.A.ABC.html"));
}

TEST(shift_jis_decodes_as_cp932_with_the_jis_forms) {
    // 0x8160 (wave dash) reads as U+301C as Python's shift_jis does; 0x8757 (Roman IV, an NEC
    // character Python's strict codec turns into U+FFFD) is kept.
    std::string text = decode_body("\x81\x60\x87\x57", "text/html; charset=Shift_JIS");
    CHECK_EQ(text, std::string("\u301C\u2163"));
    CHECK_EQ(decode_body("\x81\x60", "text/html; charset=windows-31j"), std::string("\uFF5E"));
    CHECK_EQ(decode_body("<meta charset=\"big5\">\xa4\xa4", ""), std::string("<meta charset=\"big5\">中"));
    CHECK_EQ(decode_body("ok\xff", "text/html"), std::string("ok\uFFFD"));
}

TEST(article_evidence_links_follow_the_extracted_body_sections) {
    const std::string html =
        "<nav><a href='/index#menu'>Navigation</a></nav><div class='placeholder'></div>"
        "<article><a href='https://citation.test/a_(b)'>Opening citation</a></article>"
        "<article><a href='https://reference.test/closing?part=2#summary'>Closing citation</a>"
        "<a href='https://reference.test/closing?part=2#attachments'>Attachments</a>"
        "<a href='#local'>Within the article</a>"
        "<a href='tel:5550100'>Telephone contact</a>"
        "<nav><a href='/other-story'>More stories</a></nav>"
        "<footer><a href='/privacy'>Privacy policy</a></footer>"
        "<a href='/article'>This article</a>"
        "<a href='/article#appendix'>This article's appendix</a>"
        "<a href='https://fixture@reference.test/private'>Member reference</a></article>";
    const std::string url = "https://publisher.test/article";
    const std::vector<std::string> expected{
        "https://citation.test/a_(b)", "https://reference.test/closing?part=2#summary",
        "https://reference.test/closing?part=2#attachments", "https://publisher.test/article#appendix",
    };
    const auto automatic = extract_item(html, "text/html", url, "", "", Extraction{});
    CHECK(automatic.links == expected);
    CHECK(automatic.body.find("Closing citation") != std::string::npos);
    CHECK(automatic.body.find("Telephone contact") != std::string::npos);
    CHECK(automatic.body.find("Member reference") != std::string::npos);
    CHECK(automatic.body.find("Navigation") == std::string::npos);
    Extraction configured;
    configured.body = {".placeholder", "article"};
    const auto selected = extract_item(html, "text/html", url, "", "", configured);
    CHECK(selected.links == expected);
    CHECK_EQ(selected.body, automatic.body);
    CHECK_EQ(anchors(HtmlDoc(html), url).front().first, std::string("https://publisher.test/index"));
}

TEST(article_link_extraction_handles_scalar_body_and_image_only_html) {
    const std::string url = "https://publisher.test/article";
    const std::string html = "<meta name='article-text' content='The article text'>"
        "<body><nav><a href='/news'>Navigation</a></nav><img src='/photo.jpg'></body>";
    Extraction scalar;
    scalar.body = {"xpath://meta[@name='article-text']/@content"};
    const auto read_scalar = extract_item(html, "text/html", url, "", "", scalar);
    CHECK_EQ(read_scalar.body, std::string("The article text"));
    CHECK(read_scalar.links.empty());
    const auto image_only = extract_item(html, "text/html", url, "", "", Extraction{});
    CHECK(image_only.body.empty());
    CHECK((image_only.links == std::vector<std::string>{"https://publisher.test/photo.jpg"}));
}

TEST(naver_html_comments_keep_links_to_distinct_sections) {
    OwnerPostRecipe recipe;
    recipe.public_url = "https://publisher.test/article";
    recipe.comments.emplace();
    auto& plan = *recipe.comments;
    plan.rows = "comments";
    plan.id = "id";
    plan.body = "body";
    plan.body_format = "html";
    const auto response = R"JSON({"comments":[{"id":"abcd","body":"<p>Read <a href='/source?issue=1#findings'>findings</a> and <a href='/source?issue=1#data'>data</a> <a href='mailto:desk@example.test'>contact</a></p>"}]})JSON";
    const auto page = owner_post_comment_page(response, recipe, OwnerPostLead{}, "naver.article", "", "1", json::Value::object());
    CHECK_EQ(page.items.size(), size_t{1});
    const auto& item = page.items.front();
    const std::vector<std::string> urls{"https://publisher.test/source?issue=1#findings",
                                        "https://publisher.test/source?issue=1#data"};
    CHECK(item.content.links == urls);
    CHECK_EQ(item.event.item_id, std::string("naver.article/comment/abcd"));
    CHECK_EQ(item.event.thread.str("root_id"), std::string("naver.article"));
}

TEST(public_address_guard) {
    CHECK(is_public_address("8.8.8.8"));
    CHECK(!is_public_address("10.1.2.3"));
    CHECK(!is_public_address("127.0.0.1"));
    CHECK(!is_public_address("169.254.1.1"));
    CHECK(!is_public_address("100.64.0.1"));
    CHECK(!is_public_address("192.168.0.1"));
    CHECK(!is_public_address("172.20.0.1"));
    CHECK(is_public_address("172.32.0.1"));
    CHECK(!is_public_address("::1"));
    CHECK(!is_public_address("fe80::1"));
    CHECK(!is_public_address("::ffff:10.0.0.1"));
    CHECK(is_public_address("2606:4700::1111"));
    CHECK_THROWS(resolve_public("localhost", 80));
}

TEST(ability_plans_check_requirements_and_use_engine_order) {
    const std::string recipe = R"(schema = "ghimera.watch/2"
watch_id = "harbour"
title = "Harbour notices"
schedule = "0 * * * *"
record_source = "web_news"
[[sites]]
site_id = "harbour.notices"
hosts = ["harbour.example.test"]
seeds = [{ kind = "item", url = "https://harbour.example.test/news/" }]
abilities = ["pictures", "revisit"]
revisit_after_seconds = [3600, 86400]
[sites.media]
capture = true
)";
    const auto s = load_spec_toml(recipe);
    CHECK_EQ(s.digest, spec_from_value(s.canonical_value).digest);
    CHECK_EQ(s.digest, load_spec_toml(replace_all(recipe, R"("pictures", "revisit")", R"("revisit", "pictures")")).digest);
    const auto legacy = load_spec_toml(replace_all(recipe, R"(abilities = ["pictures", "revisit"])", ""));
    const auto plan = plan_abilities(legacy.sites.front());
    CHECK_EQ(plan.ordered.size(), 2U);
    CHECK(plan.ordered.front()->id == Ability::revisit);
    CHECK(plan.has(Ability::pictures));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "capture = true", "capture = false")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "pictures", "made_up")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "pictures", "revisit")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "\"pictures\", ", "")));
    Site site;
    site.site_id = "sample";
    site.seeds.emplace_back().kind = "jetstream";
    for (auto rule : ability_registry()) {
        std::vector<std::string> names{rule.name};
        CHECK_THROWS(plan_abilities(site, &names));
    }
    site.seeds.front().kind = "list";
    site.conversation.emplace();
    std::vector<std::string> comments{"comments"};
    CHECK_THROWS(plan_abilities(site, &comments));
    for (const auto& name : seed_kinds()) CHECK(reader_for(name) != nullptr);
    CHECK(!reader_for("unknown"));
}

TEST(json_reads_use_exact_non_owning_key_slices) {
    auto row = json::Value::object();
    row.set("edition", 3);
    row.set("edition-extra", "later");
    const std::string_view fields = "xxedition-extra";
    const auto key = fields.substr(2, 7);
    CHECK_EQ(row.integer(key), 3);
    CHECK_EQ(std::as_const(row).find(key)->as_int(), 3);
    CHECK_EQ(row.str(fields.substr(2)), std::string("later"));
    CHECK(row.erase(key));
    CHECK(!row.has(key) && row.has("edition-extra"));
}

TEST(snapshot_member_hashes_the_exact_stream_and_refuses_overwrite_or_length_drift) {
    const auto dir = temp_dir(), path = dir + "/member";
    const std::string bytes(140000, '\0');
    auto stream = anonymous_file(dir);
    CHECK_EQ(std::fwrite(bytes.data(), 1, bytes.size(), stream.get()), bytes.size());
    CHECK_EQ(stage_snapshot_file(path, stream.get(), bytes.size()), sha256_hex(bytes));
    CHECK_EQ(read_file(path), bytes);
    CHECK_THROWS(stage_snapshot_file(path, stream.get(), 0));
    CHECK_THROWS(stage_snapshot_file(dir + "/short", stream.get(), bytes.size() + 1));
    CHECK_THROWS(stage_snapshot_file(dir + "/long", stream.get(), bytes.size() - 1));
    CHECK_EQ(read_file(path), bytes);
    CHECK_EQ(stage_snapshot_file(dir + "/empty", anonymous_file(dir).get(), 0), sha256_hex(""));
}

TEST(atomic_replacement_keeps_modes_under_a_private_umask_and_cleans_failed_staging) {
    namespace fs = std::filesystem;
    const auto dir = temp_dir(), path = dir + "/snapshot", other = dir + "/earlier";
    write_file_atomic(other, "unrelated");
    fs::create_hard_link(other, path + ".tmp." + std::to_string(::getpid()));
    struct Mask {
        mode_t previous = ::umask(0077);
        ~Mask() { ::umask(previous); }
    } mask;
    write_file_atomic(path, "first", 0640);
    CHECK_EQ(static_cast<unsigned>(fs::status(path).permissions()), 0640U);
    write_file_atomic(path, "second");
    CHECK_EQ(static_cast<unsigned>(fs::status(path).permissions()), 0600U);
    CHECK_EQ(read_file(path), std::string("second"));
    CHECK_EQ(read_file(other), std::string("unrelated"));
    CHECK(!create_exclusive(path, "third"));
    CHECK_EQ(read_file(path), std::string("second"));
    fs::create_directory(dir + "/occupied");
    bool refused = false;
    try { write_file_atomic(dir + "/occupied", "cannot replace a directory"); }
    catch (const std::runtime_error&) { refused = true; }
    CHECK(refused && fs::is_directory(dir + "/occupied"));
    for (const auto& item : fs::directory_iterator(dir))
        CHECK(!item.path().filename().string().starts_with(".ghimera-object-"));
}

TEST(exclusive_publication_keeps_one_complete_winner_and_never_overwrites_it) {
    namespace fs = std::filesystem;
    const auto dir = temp_dir(), path = dir + "/shared";
    std::array<std::thread, 8> workers;
    std::array<int, 8> wins{};
    for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::thread([&, i] {
            try {
                wins[i] = create_exclusive(path, std::string(16383 + i, static_cast<char>('A' + i)));
            } catch (...) {
                wins[i] = -1;
            }
        });
    }
    for (auto& task : workers) task.join();
    CHECK_EQ(std::count(wins.begin(), wins.end(), 1), 1);
    CHECK_EQ(std::count(wins.begin(), wins.end(), 0), 7);
    const auto which = std::find(wins.begin(), wins.end(), 1) - wins.begin();
    CHECK_EQ(read_file(path), std::string(16383 + which, static_cast<char>('A' + which)));
    CHECK_EQ(fs::hard_link_count(path), 1u);
    CHECK(!create_exclusive(path, "different"));
    CHECK_THROWS(create_exclusive(dir + "/short", anonymous_file(dir).get(), 100));
    for (const auto& p : fs::directory_iterator(dir)) CHECK(p.path() == path);
}

TEST(original_links_reuse_encoded_siblings_and_refuse_directory_substitution) {
    const auto root = temp_dir();
    const auto dir = root + "/originals";
    make_dirs(dir);
    int encoded = 0;
    auto next = [&] { return std::to_string(++encoded); };
    DurableLinks batch;
    CHECK(batch.stage(dir + "/a", next));
    CHECK(batch.stage(dir + "/b", next));
    CHECK(!batch.stage(dir + "/a", next));
    CHECK_THROWS(batch.stage(root + "/elsewhere", next));
    CHECK_EQ(encoded, 2);
    batch.seal();
    CHECK_EQ(read_file(dir + "/a"), std::string("1"));
    CHECK_EQ(read_file(dir + "/b"), std::string("2"));
    CHECK(!batch.stage(dir + "/b", next));
    CHECK_EQ(encoded, 2);
    std::filesystem::rename(dir, root + "/previous");
    make_dirs(dir);
    CHECK_THROWS(batch.seal());
}
