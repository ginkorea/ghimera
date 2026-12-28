// The older watch's schedules, files and records, and the decisions a run keeps.
#include <filesystem>
#include <fstream>

#include "decision_book.hpp"
#include "item.hpp"
#include "pace.hpp"
#include "registry.hpp"
#include "runner.hpp"
#include "sink.hpp"
#include "spec.hpp"
#include "standing.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"
#include "watch_files.hpp"

using namespace ghn;

std::string temp_dir();

namespace {

constexpr double kNoon = 1798113600.0;  // 2026-12-24T12:00:00Z

std::string site(const std::string& id, const std::string& more = "") {
    return "[[sites]]\nsite_id = \"" + id + "\"\nhosts = [\"site.test\"]\nseeds = [{ url = \"https://site.test/" + id +
           "\", kind = \"item\" }]\n" + more;
}

Spec watch(const std::string& sites, const std::string& schedule = "0 * * * *", const std::string& schema = "ghimera.watch/2",
           const std::string& id = "w") {
    return load_spec_toml("schema = \"" + schema + "\"\nwatch_id = \"" + id + "\"\ntitle = \"W\"\nrecord_source = \"outlet_fetch\"\n"
                          "schedule = \"" + schedule + "\"\nschedule_timezone = \"Asia/Tokyo\"\n" + sites);
}

std::string ids(const Spec& spec) {
    std::string out;
    for (const auto& one : spec.sites) out += one.site_id + " ";
    return out;
}

std::string decisions(const std::string& id, const std::string& host, const std::string& robots = "obey") {
    return "schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"" + id + "\"\nsources = [\"outlet_fetch\"]\nhosts = [\"" + host +
           "\"]\ndecision = \"collect\"\nrobots = \"" + robots + "\"\n";
}

struct OnePage : Transport {
    Response get(const FetchRequest& req) override {
        Response r;
        r.url = r.final_url = req.url;
        const bool rules = ends_with(req.url, "/robots.txt");
        r.headers["content-type"] = rules ? "text/plain" : "text/html; charset=utf-8";
        r.headers["etag"] = "\"tag\"";
        r.body = rules ? "User-agent: *\nDisallow: /\n"
                       : "<html><title>記事</title><article>本文 <a href=\"https://site.test/more\">more</a></article></html>";
        r.status = 200;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "chrome145"; }
};

struct Desk {
    std::string dir = temp_dir();
    State state{dir + "/state", true};
    double clock = kNoon;
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { clock += s; }, 11, 1e9};
    OnePage net;
    Decisions rules;
    Desk() { rules.load_toml(decisions("d", "site.test")); }
    json::Value read(const Spec& spec, const std::string& run = "r1") {
        auto items = Runner(net, state, pacer, rules).run(spec, run).items;
        CHECK_EQ(items.size(), size_t(1));
        return items.empty() ? json::Value::object() : items.front();
    }
};

const std::string kOverride = "[sites.robots]\nmode = \"override\"\nreason = \"public notices\"\ndecided_by = \"The Owner\"\n";

}  // namespace

TEST(a_site_keeps_its_own_time_and_the_others_keep_the_file_s) {
    const auto spec = watch(site("hourly") + site("daily", "schedule = \"30 21 * * *\"\n") + site("never", "schedule = \"0 0 29 2 *\"\n"));
    CHECK_EQ(utc_iso(next_run_after(spec, kNoon)), std::string("2026-12-24T12:30:00Z"));  // 21:30 in Tokyo
    auto due = spec;
    keep_due_sites(due, kNoon + 1800, kNoon + 1805);
    CHECK_EQ(ids(due), std::string("daily "));
    due = spec;
    keep_due_sites(due, kNoon + 1800, kNoon + 3700);  // the program was busy past the next hour
    CHECK_EQ(ids(due), std::string("hourly daily "));
    CHECK_EQ(due.digest, spec.digest);
    due = watch(site("a") + site("b"));
    keep_due_sites(due, kNoon + 60, kNoon + 61);  // without own times nothing is left out
    CHECK_EQ(ids(due), std::string("a b "));
}

TEST(a_site_s_schedule_is_a_new_setting) {
    const auto plain = watch(site("a"));
    CHECK(!plain.canonical_value.find("sites")->as_array().front().has("schedule"));
    CHECK(watch(site("a", "schedule = \"5 * * * *\"\n")).digest != plain.digest);
    CHECK_THROWS(watch(site("a", "schedule = \"5 * * * *\"\n"), "0 * * * *", "ghimera.watch/1"));
    try { watch(site("a", "schedule = \"61 * * * *\"\n")); CHECK(false); }
    catch (const SpecError& e) { CHECK(std::string(e.what()).find("sites[0][a].schedule") != std::string::npos); }
}

TEST(serve_takes_up_a_changed_file_at_its_next_look) {
    WatchBook book;
    const auto idle = [](const std::string&) { return false; };
    CHECK_EQ(book.update({{"w", watch(site("a"), "0 0 29 2 *")}}, kNoon).size(), size_t(1));
    CHECK(book.update({{"w", watch(site("a"), "0 0 29 2 *")}}, kNoon + 60).empty());  // the same file says nothing
    CHECK(book.due(kNoon + 86400, idle).empty());
    const auto lines = book.update({{"w", watch(site("a"), "* * * * *")}}, kNoon);
    CHECK_EQ(lines.size(), size_t(1));
    CHECK_EQ(lines.front().str("next_run"), std::string("2026-12-24T12:01:00Z"));
    CHECK(book.due(kNoon + 59, idle).empty());
    CHECK(book.due(kNoon + 60, [](const std::string&) { return true; }).empty());  // a running watch is not started twice
    const auto fires = book.due(kNoon + 200, idle);
    CHECK_EQ(fires.size(), size_t(1));
    CHECK_EQ(utc_iso(fires.front().at), std::string("2026-12-24T12:01:00Z"));
    CHECK(book.due(kNoon + 200, idle).empty());
    book.update({}, kNoon + 200);
    CHECK(book.due(kNoon + 86400, idle).empty());
}

TEST(a_folder_is_read_by_watch_and_a_file_that_does_not_load_is_named) {
    const auto dir = temp_dir();
    const auto put = [&](const std::string& name, const std::string& text) { std::ofstream(dir + "/" + name) << text; };
    const auto head = [](const std::string& schedule) {
        return "schema = \"ghimera.watch/1\"\nwatch_id = \"w\"\ntitle = \"W\"\nrecord_source = \"outlet_fetch\"\nschedule = \"" + schedule + "\"\n";
    };
    put("a.toml", head("0 * * * *") + site("a"));
    put("b.toml", head("5 * * * *") + site("b"));
    put("broken.toml", "schema = ");
    put("never.toml", head("0 0 31 2 *") + site("n"));
    put("notes.txt", "x");
    std::vector<std::string> refused;
    const auto watches = load_watch_folder(dir, [&](const std::string& path, const std::string&) { refused.push_back(path); });
    CHECK_EQ(watches.size(), size_t(1));
    CHECK_EQ(watches.at("w").schedule, std::string("5 * * * *"));  // the last path wins
    CHECK_EQ(join(refused, " "), dir + "/broken.toml " + dir + "/never.toml");
}

TEST(a_recipe_s_own_robots_override_is_recorded_on_the_item) {
    Desk d;
    const auto item = d.read(watch(site("a", kOverride)));
    CHECK_EQ(item.find("provenance")->str("robots"), std::string("robots_override:recipe:the-owner"));
    CHECK_EQ(item.find("watch")->str("robots_reason"), std::string("public notices"));
    CHECK_EQ(watch_item_of(item).str("robots"), std::string("overridden"));
    DirectoryStore store(d.dir + "/out");
    FeedSink sink({}, store, d.state, d.rules);
    CHECK_EQ(sink.write("outlet_fetch", {item}, {}, kNoon).integer("written"), int64_t(1));
    auto unexplained = item;
    unexplained.find("watch")->set("robots_reason", "");
    CHECK_THROWS(sink.write("outlet_fetch", {unexplained}, {}, kNoon));
}

TEST(a_watch_item_and_an_external_item_hold_the_same_record) {
    Desk d;
    const auto spec = watch(site("a", kOverride));
    const auto item = d.read(spec);
    const auto old = watch_item_of(item);
    CHECK_EQ(old.str("schema"), std::string("ghimera.watch-item/1"));
    CHECK_EQ(old.str("body"), std::string("本文 more"));
    CHECK_EQ(old.str("etag"), std::string("\"tag\""));
    CHECK_EQ(old.find("links")->size(), size_t(1));
    CHECK(!old.has("event_start") && !old.has("grounded_from"));
    const auto back = external_item_of(old, spec, "r1", d.rules.gate("outlet_fetch", "site.test"));
    check_item(back);
    CHECK_EQ(watch_line(watch_item_of(back)), watch_line(old));
    CHECK_EQ(back.find("provenance")->str("robots"), item.find("provenance")->str("robots"));
}

TEST(a_run_s_files_survive_a_stop_and_a_reused_run_id) {
    Desk d;
    const auto root = temp_dir();
    const WatchFiles files(root);
    const auto spec = watch(site("a", kOverride));
    const auto item = d.read(spec);
    { WatchFileRun(files, d.state, spec, "r1", "node").stage(item); }  // and the program stops
    const auto recovered = files.deliver(d.state, "w");
    CHECK_EQ(recovered.integer("items_new"), int64_t(1));
    CHECK_EQ(recovered.find("refusals")->as_array().front().str("reason"), std::string("interrupted_archive_run"));
    CHECK_EQ(read_file(root + "/" + recovered.str("items_file")), watch_line(watch_item_of(item)) + "\n");
    CHECK(files.deliver(d.state, "w").is_null());

    const auto result = [&](const std::string& run, bool later) {
        WatchFileRun open(files, d.state, spec, run, "node");
        open.stage(item);
        auto receipt = recovered;
        receipt.set("run_id", run);
        return open.finish(receipt, later);
    };
    CHECK(ends_with(recovered.str("items_file"), "/w.r1.items.jsonl"));
    CHECK(ends_with(result("r1", false).str("items_file"), "/w.r1-2.items.jsonl"));
    CHECK(result("r2", true).is_null());  // the daemon stops; the same run goes on after it
    const auto whole = result("r2", false);
    CHECK_EQ(whole.integer("items_new"), int64_t(2));
    CHECK_THROWS(WatchFiles(root + "/absent"));
    std::filesystem::create_directory_symlink(root, root + "-link");
    CHECK_THROWS(WatchFiles(root + "-link"));
}

TEST(a_run_keeps_the_decisions_it_started_with) {
    const auto path = temp_dir() + "/decisions.toml";
    const auto put = [&](const std::string& text) { std::ofstream(path, std::ios::trunc) << text; };
    put(decisions("first", "one.test"));
    DecisionBook book({path}, true);
    const auto allows = [](const std::shared_ptr<const Decisions>& d, const std::string& host) { return d->gate("outlet_fetch", host).ok; };
    const auto one = book.begin("a", "1");
    put(decisions("second", "two.test"));
    const auto two = book.begin("b", "1");
    CHECK(allows(one->decisions, "one.test") && !allows(one->decisions, "two.test"));
    CHECK(allows(two->decisions, "two.test") && !allows(two->decisions, "one.test"));
    CHECK(allows(book.decisions_of("a", "1"), "one.test"));
    put("schema = ");
    const auto three = book.begin("c", "1");
    CHECK(allows(three->decisions, "two.test") && !three->kept.empty() && two->kept.empty());
    CHECK(book.credit("a", "1", json::Value("batch")));
    CHECK_EQ(book.end("a", "1").size(), size_t(1));
    CHECK(!book.credit("a", "1", json::Value("late")));
    CHECK(allows(book.decisions_of("a", "1"), "two.test"));  // a run that is over is judged by the latest

    put(decisions("first", "one.test"));
    DecisionBook fixed({path}, false);
    put(decisions("second", "two.test"));
    CHECK(allows(fixed.begin("a", "1")->decisions, "one.test"));
    put("schema = ");
    CHECK_THROWS(DecisionBook({path}, false));
}

TEST(public_archive_rows_require_explicit_scope_and_a_distinct_output) {
    const std::string recipe = R"(schema="ghimera.watch/2"
watch_id="bulletin"
title="Bulletin"
record_source="forum_web"
schedule="0 * * * *"
[[sites]]
site_id="room"
hosts=["bulletin.example.test"]
seeds=[{kind="item",url="https://bulletin.example.test/news/one"}]
item_kind="channel_message"
terms_decision="public"
public_paths=["/news"]
stop=["/news/excluded"]
[sites.message_rows]
row="article"
id_attribute="data-id"
body=".body"
next=".next"
)";
    const auto spec = load_spec_toml(recipe);
    const auto& room = spec.sites.front();
    const auto* reader = reader_for(room, room.seeds.front());
    CHECK(reader && reader->kind == ReaderKind::rows && reader->route == Route::site);
    CHECK(room.allows_public_url("https://bulletin.example.test/news/month/2018"));
    CHECK(!room.allows_public_url("http://bulletin.example.test/news"));
    CHECK(!room.allows_public_url("https://bulletin.example.test/newsletter"));
    CHECK(!room.allows_public_url("https://bulletin.example.test/news/excluded"));
    CHECK(!room.allows_public_url("https://other.example.test/news"));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "bulletin.example.test", "discord.com")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "forum_web", "discord")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "public_paths", "discord_public_paths")));
    CHECK_THROWS(load_spec_toml(replace_all(recipe, "terms_decision=\"public\"", "")));
}

TEST(event_providers_bind_format_language_and_authentication_separately) {
    const std::string feed = R"(schema="ghimera.watch/2"
watch_id="local"
title="Local bulletin"
record_source="first_alert"
schedule="0 * * * *"
[[sites]]
site_id="events"
hosts=["events.example.test"]
seeds=[{kind="first_alert",url="https://events.example.test/changes"}]
[sites.first_alert]
)";
    const auto bulletin = load_spec_toml(feed + "provider='bulletin'\nformat='hazard_feed'\nlanguage='ko'");
    const auto& adapted = *bulletin.sites.front().first_alert;
    CHECK(adapted.format == EventFormat::hazard_feed);
    CHECK_EQ(adapted.language, "ko");
    CHECK(!adapted.legacy);
    const auto old = load_spec_toml(feed + "provider='jma'");
    const auto& prior = *old.sites.front().first_alert;
    CHECK_EQ(prior.language, "ja");
    CHECK(prior.legacy && prior.format == adapted.format);
    CHECK(!old.canonical_value.find("sites")->as_array().at(0).find("first_alert")->has("format"));
    CHECK_THROWS(load_spec_toml(feed + "provider='jma'\nformat='hazard_feed'"));
    CHECK_THROWS(load_spec_toml(feed + "provider='local'"));
    CHECK_THROWS(load_spec_toml(feed + "provider='local'\nformat='outage_annotations'"));
    CHECK_THROWS(load_spec_toml(feed + "provider='local'\nformat='hazard_feed'\ncredential_env='UNUSED'"));
    CHECK_THROWS(load_spec_toml(feed + "provider='not:scoped'\nformat='hazard_feed'"));
}

TEST(record_contracts_preserve_wire_names_and_publication_restrictions) {
    const std::vector<std::string> prior = {
        "web_news", "official_media", "bluesky", "reddit", "youtube", "telegram", "forum_web",
        "first_alert", "naver", "discord", "ptt", "outlet_fetch", "calendar", "web_ranking"};
    CHECK_EQ(record_contracts().size(), prior.size());
    CHECK(item_sources().size() >= prior.size());
    for (size_t i = 0; i < prior.size(); ++i) {
        const auto& label = prior.at(i);
        CHECK_EQ(item_sources().at(i), label);
        const auto& rule = record_contract(label);
        CHECK_EQ(rule.name, label);
        CHECK_EQ(rule.public_paths(), label == "discord");
        CHECK_EQ(rule.replay_only_api(), label == "discord");
        CHECK_EQ(rule.links_from_text(), label != "ptt");
        CHECK_EQ(rule.supports_restricted_origin(), label == "ptt");
        CHECK_EQ(rule.queue == StandingQueue::disjoint_seeds, label == "ptt");
        CHECK_EQ(rule.queue == StandingQueue::per_watch, label == "outlet_fetch");
        CHECK_EQ(rule.published_articles(), label == "web_news" || label == "official_media");
        CHECK_EQ(rule.refreshable, label == "web_news");
        CHECK_EQ(rule.withdrawals == Withdrawal::stream, label == "bluesky");
        CHECK_EQ(rule.withdrawals == Withdrawal::mapped_api, label == "discord");
    }
    CHECK_EQ(join(person_sources(), ","), "bluesky,reddit,youtube");
    const auto& custom = record_contract("local_archive");
    CHECK(custom.name.empty());
    CHECK(custom.authors == AuthorScope::site);
    CHECK(custom.extension == RecordExtension::none);
    CHECK(custom.withdrawals == Withdrawal::none);
    CHECK(!custom.published_articles() && !custom.refreshable && !custom.public_paths());
}

TEST(only_known_source_names_are_delivered_unless_asked) {
    Desk d;
    auto item = d.read(watch(site("a", kOverride)));
    item.set("record_source", "island_news");
    CHECK(undeliverable_source("outlet_fetch").empty());
    CHECK(undeliverable_source("island_news").find("--any-source") != std::string::npos);
    CHECK_THROWS(check_item(item));
}
