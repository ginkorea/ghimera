// The runner over a fake transport: ids identical to the Python core, conversations growing
// across revisits (incremental 5ch reads, whole snapshots), post items once, the terms gate
// before any request, rude mode recorded, blocks held, unchanged pages emitting nothing.
#include <algorithm>
#include <map>
#include <set>

#include <zip.h>

#include "api.hpp"
#include "fetch.hpp"
#include "gateway.hpp"
#include "fake_service.hpp"
#include "index.hpp"
#include "item.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "publisher.hpp"
#include "publisher_state.hpp"
#include "records.hpp"
#include "runner.hpp"
#include "page_revisits.hpp"
#include "revisit.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"
#include "video_channel.hpp"
#include "video_import.hpp"

using namespace ghn;

#include "runner_fixture.hpp"
using runner_fixture::FakeTransport;
using runner_fixture::Harness;
using runner_fixture::kFix;

std::vector<const json::Value*> of_kind(const RunResult& r, const std::string& kind) {
    std::vector<const json::Value*> out;
    for (const auto& it : r.items)
        if (it.find("watch")->str("item_kind") == kind) out.push_back(&it);
    return out;
}

TEST(ranked_html_snapshots_validate_before_advancing_and_roll_over_locally) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.charts"
sources = ["web_ranking"]
hosts = ["charts.test"]
decision = "collect"
robots = "obey"
)");
    const auto spec = load_spec_toml(R"toml(schema = "ghimera.watch/2"
watch_id = "charts"
title = "Synthetic ranks"
record_source = "web_ranking"
schedule = "*/30 * * * *"
[[sites]]
site_id = "daily"
hosts = ["charts.test"]
terms_decision = "test.charts"
[sites.extraction]
timezone = "Asia/Shanghai"
language = "zh-Hans"
[[sites.seeds]]
kind = "ranked_html"
url = "https://charts.test/live"
[sites.seeds.ranked_chart]
kind = "aggregate"
name = "Current ranks"
rows = ".row"
rank = ".rank"
headline = "a.headline"
platform = "xpath:substring-before(.//small, ' · ')"
heat = "xpath:substring-after(.//small, ' · ')"
date = "xpath:string(//time/@datetime)"
min_rows = 2
)toml");
    const auto& url = spec.sites.front().seeds.front().url;
    const auto first = R"(<div class="row"><b class="rank">1</b><a class="headline" href="https://one.test/post#section">Story A</a><small>One · 123</small></div>)";
    const auto second = R"(<div class="row"><b class="rank">2.</b><a class="headline" href="/posts/2">Story B</a></div>)";
    const auto bad = R"(<div class="row"><b class="rank">1</b><a class="headline" href="/different">Duplicate rank</a></div>)";
    const auto changed = R"(<div class="row"><b class="rank">2</b><a class="headline" href="/posts/corrected">Story B</a></div>)";
    h.net.page("https://charts.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.clock = *parse_instant("2026-12-15T15:40:00Z");
    auto serve = [&](const std::string& body, const std::string& etag, const std::string& chart_day = "2026-12-14") {
        h.net.page(url, "<time datetime=\"" + chart_day + "\"></time>" + body);
        h.net.pages[url].headers["etag"] = etag;
        h.net.revalidate.insert(url);
    };
    serve(std::string(second) + first, "first");
    const auto initial = h.run(spec);
    CHECK(initial.items.size() == 1);
    const auto& item = initial.items.at(0);
    check_item(item);
    CHECK(item.str("published_at").empty());
    const auto* snapshot = item.find("provider_record")->find("ranking");
    CHECK(snapshot && snapshot->str("chart_date") == "2026-12-14");
    CHECK(snapshot->str("date_basis") == "provider");
    auto rows = snapshot->find("rows")->as_array();
    CHECK(rows.size() == 2 && rows[0].integer("rank") == 1 && rows[1].integer("rank") == 2);
    CHECK(rows[0].str("url") == "https://one.test/post#section");
    CHECK(rows[0].str("platform") == "One" && rows[0].str("heat") == "123");
    CHECK(rows[1].str("url") == "https://charts.test/posts/2");
    CHECK(initial.raw.size() == 1);

    const auto cached = h.run(spec);
    CHECK(cached.items.empty());
    const auto* check = cached.receipt.find("ranked_charts")->find("daily");
    CHECK(check->integer("http_status") == 304);
    CHECK(check->str("chart_date") == "2026-12-14");
    CHECK(check->str("observation_date") == "2026-12-15");
    CHECK(check->str("snapshot_sha256") == snapshot->str("snapshot_sha256"));
    CHECK(check->str("body_sha256") == initial.raw.front().sha256);

    // Checkpoints from older daemons have validators but no snapshot binding.
    h.state.control_erase("ranked_html_snapshot", "ranked_html:" + spec.watch_id + ":" + spec.digest + ":daily:2026-12-15");
    const auto upgraded = h.run(spec);
    CHECK(h.net.requests.back().headers.empty());
    CHECK(upgraded.items.empty());
    CHECK(upgraded.receipt.find("ranked_charts")->find("daily")->str("snapshot_sha256") == snapshot->str("snapshot_sha256"));

    serve(std::string(first) + second, "reordered");
    CHECK(h.run(spec).items.empty());
    serve(std::string(first) + second, "invalid-date", "2026-02-30");
    const auto invalid_date = h.run(spec);
    CHECK(invalid_date.items.empty());
    CHECK(!invalid_date.receipt.has("ranked_charts"));
    serve(std::string(first) + bad, "invalid");
    const auto refused = h.run(spec);
    CHECK(refused.items.empty());
    CHECK(refused.receipt.find("refusals")->as_array().front().str("reason") == "ranked_chart_unreadable");
    CHECK(!refused.receipt.has("ranked_charts"));
    serve(std::string(first) + changed, "invalid");
    const auto correction = h.run(spec);
    CHECK(correction.items.size() == 1 && correction.items.front().integer("version") == 2);
    CHECK(correction.items.front().str("item_id") == item.str("item_id"));

    h.clock = *parse_instant("2026-12-15T16:00:00Z");
    serve(std::string(first) + changed, "new-date", "2026-12-16");
    const auto next = h.run(spec);
    CHECK(h.net.requests.back().headers.empty());
    CHECK(next.items.size() == 1 && next.items.front().integer("version") == 1);
    CHECK(next.items.front().str("item_id") != item.str("item_id"));
    CHECK(next.items.front().find("provider_record")->find("ranking")->str("chart_date") == "2026-12-16");
    CHECK(next.receipt.find("ranked_charts")->find("daily")->str("observation_date") == "2026-12-16");

    // A recipe revision can advance the item while the previous recipe's HTTP cache survives.
    auto changed_recipe = spec.canonical_value;
    auto& revised_site = changed_recipe.find("sites")->as_array().front();
    auto& revised_seed = revised_site.find("seeds")->as_array().front();
    revised_seed.find("ranked_chart")->set("name", "Revised display name");
    const auto revised = spec_from_value(changed_recipe);
    const auto revised_chart = h.run(revised);
    CHECK(revised_chart.items.at(0).integer("version") == 2);
    CHECK(revised_chart.items.at(0).str("item_id") == next.items.at(0).str("item_id"));

    const auto restored = h.run(spec);
    CHECK(h.net.requests.back().headers.empty());
    CHECK(restored.items.size() == 1);
    CHECK(restored.items.at(0).integer("version") == 3);
    CHECK(restored.items.at(0).str("item_id") == next.items.at(0).str("item_id"));
    CHECK(restored.items.at(0).str("title") == "Current ranks");
    const auto restored_check = h.run(spec);
    CHECK(restored_check.items.empty());
    CHECK(restored_check.receipt.find("ranked_charts")->find("daily")->integer("http_status") == 304);
}

TEST(original_capture_sends_validators_only_to_the_requested_hop) {
    Harness h;
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/1"
watch_id = "capture"
title = "Conditional fixture"
record_source = "ptt"
schedule = "0 0 * * *"
[[sites]]
site_id = "capture"
hosts = ["forum.ptt.test"]
seeds = [{url = "https://forum.ptt.test/conditional", kind = "item"}]
)");
    const auto& url = spec.sites[0].seeds[0].url;
    h.net.page("https://forum.ptt.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(url, "", "text/html", 304);
    RunnerOptions options;
    options.response_only = true;
    Runner runner(h.net, h.state, h.pacer, h.decisions, options);
    const std::vector<std::pair<std::string, std::string>> validators = {
        {"If-None-Match", "W/\"original\""}, {"If-Modified-Since", "Wed, 09 Dec 2026 09:00:00 GMT"},
    };
    const auto result = runner.capture(spec, "conditional", validators);
    CHECK(h.net.requests.size() == 2);
    const auto& report = result.receipt.find("hosts")->as_array().at(0);
    CHECK_EQ(report.integer("requests"), 2);
    CHECK_EQ(report.integer("robots_requests"), 1);
    CHECK(h.net.requests[0].url == "https://forum.ptt.test/robots.txt");
    CHECK(h.net.requests[0].headers.empty());
    CHECK(h.net.requests[1].url == url);
    CHECK(h.net.requests[1].headers == validators);
    CHECK(!h.net.requests[1].follow_redirects);
    CHECK(result.response && result.response->status == 304 && result.response->body.empty());
}

TEST(api_credentials_are_header_only_and_a_redirect_never_gets_them) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.api"
sources = ["forum_web"]
hosts = ["records.example.test"]
decision = "collect"
robots = "api_terms"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "api-test"
title = "API fixture"
record_source = "forum_web"
schedule = "0 0 * * *"
[[sites]]
site_id = "api"
hosts = ["records.example.test"]
[[sites.seeds]]
url = "https://records.example.test/data"
kind = "api"
[sites.seeds.api]
credential_env = "GHIMERA_TEST_API_KEY"
credential_header = "X-Api-Key"
[sites.seeds.records]
path = "items"
id = "{id}"
title = "{title}"
published = "date"
)");
    const auto page = spec.sites.front().seeds.front().url;
    h.net.page(page, "", "text/plain", 302);
    h.net.pages[page].headers["location"] = "https://records.example.test/elsewhere";
    ::setenv("GHIMERA_TEST_API_KEY", "synthetic-api-secret", 1);
    const auto result = h.run(spec);
    ::unsetenv("GHIMERA_TEST_API_KEY");
    CHECK(result.items.empty());
    CHECK_EQ(h.net.requests.size(), size_t(1));
    const auto& request = h.net.requests.front();
    CHECK_EQ(request.url, page);
    CHECK_EQ(request.headers.size(), size_t(1));
    CHECK_EQ(request.headers.front().first, std::string("X-Api-Key"));
    CHECK_EQ(request.headers.front().second, std::string("synthetic-api-secret"));
    CHECK(!request.follow_redirects && !request.record && request.cookies.empty());
    CHECK(json::dump(result.receipt).find("synthetic-api-secret") == std::string::npos);
}

TEST(api_restart_keeps_committed_versions_when_a_later_row_fails) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.api"
sources = ["forum_web"]
hosts = ["records.example.test"]
decision = "collect"
robots = "api_terms"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "api-resume"
title = "API fixture"
record_source = "forum_web"
schedule = "0 0 * * *"
[[sites]]
site_id = "api"
hosts = ["records.example.test"]
max_items_per_run = 3
[[sites.seeds]]
url = "https://records.example.test/data"
kind = "api"
[sites.seeds.api]
cursor_path = "next"
cursor_parameter = "after"
[sites.seeds.records]
path = "items"
id = "{id}"
title = "{title}"
published = "date"
)");
    const auto& seed = spec.sites.front().seeds.front();
    const auto next = api_url(seed, "second");
    h.net.page(seed.url, R"({"next":"second","items":[{"id":"updated","title":"Older","date":"2026-12-09T09:00:00Z"},
        {"id":"updated","title":"Newer","date":"2026-12-09T09:00:00Z"},
        {"id":"tail","title":"Deferred","date":"2026-12-09T09:00:00Z"}]})", "application/json");
    h.net.page(next, R"({"items":[{"id":"next","title":"Next page","date":"2026-12-09T09:00:00Z"}]})", "application/json");
    auto collect = [&](State& state, bool fail_tail) {
        Pacer pacer(state, 4, [&] { return h.clock; }, [&](double delay) { h.clock += delay; }, 11, 1e9);
        RunnerOptions options;
        options.stage_items = [&](const json::Value& item, const json::Array&, const RawBody& raw) {
            state.stage_delivery("local", spec.record_source, json::dump(item), 1, raw.sha256,
                                 raw.content_type, raw.body);
            if (fail_tail && item.str("title") == "Deferred") throw std::runtime_error("synthetic staging failure");
        };
        return Runner(h.net, state, pacer, h.decisions, options).run(spec, utc_stamp(h.clock));
    };

    const auto failed = collect(h.state, true);
    CHECK_EQ(failed.items.size(), size_t(2));
    if (failed.items.size() != 2) return;
    CHECK_EQ(failed.items[0].str("item_id"), failed.items[1].str("item_id"));
    CHECK_EQ(failed.items[0].integer("version"), 1);
    CHECK_EQ(failed.items[1].integer("version"), 2);
    CHECK_EQ(h.state.pending_deliveries("local", spec.record_source).size(), size_t(2));
    CHECK(!h.state.item(spec.watch_id, "api:tail"));
    CHECK_EQ(h.net.count(next), 0);

    State reopened(h.dir + "/state", true);
    const auto resumed = collect(reopened, false);
    CHECK_EQ(resumed.items.size(), size_t(2));
    if (resumed.items.size() >= 2) {
        CHECK_EQ(resumed.items[0].str("title"), "Deferred");
        CHECK_EQ(resumed.items[1].str("title"), "Next page");
    }
    CHECK_EQ(h.net.count(seed.url), 1);
    CHECK_EQ(h.net.count(next), 1);
    CHECK_EQ(reopened.pending_deliveries("local", spec.record_source).size(), size_t(4));
    const auto updated = reopened.item(spec.watch_id, "api:updated");
    CHECK(updated.has_value());
    if (updated) CHECK_EQ(updated->version, 2);

    // A legacy binary can replace the buffered page without clearing the compact row.
    const auto checkpoint = sha256_hex(spec.watch_id + "\n" + spec.digest + "\napi\n" + seed.url);
    const auto replacement = R"({"items":[{"id":"replacement","title":"After rollback","date":"2026-12-09T09:00:00Z"}]})";
    auto legacy = json::Value::object();
    legacy.set("body", replacement);
    legacy.set("type", "application/json");
    legacy.set("row_binding", sha256_hex("\n" + sha256_hex(h.net.pages.at(seed.url).body)));
    reopened.control_set("api_progress", checkpoint, json::dump(legacy));
    reopened.control_set("api_committed_row", checkpoint, "2");
    const auto after_rollback = collect(reopened, false);
    CHECK_EQ(after_rollback.items.size(), size_t(1));
    if (!after_rollback.items.empty()) CHECK_EQ(after_rollback.items.front().str("title"), "After rollback");
    CHECK(!reopened.control_get("api_committed_row", checkpoint));
}

TEST(watch_request_keeps_its_item_budget_when_the_process_reopens_state) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.request"
sources = ["outlet_fetch"]
hosts = ["example.test"]
decision = "collect"
robots = "obey"
)");
    const auto request = watch_request_from_value(json::parse(R"({
        "schema": "ghimera.watch-request/1", "request_id": "recovery",
        "record_source": "outlet_fetch", "requested_by": "fixture", "reason": "Read source",
        "lists": [{"url": "https://example.test/index"}], "max_items": 1
    })"));
    h.net.page("https://example.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://example.test/index", "<a href='/first'>First</a>");
    h.net.page("https://example.test/first", "<article>Original evidence.</article>");
    RunnerOptions options;
    options.watch_request_max_items = request.max_items;
    const std::string run_id = "agenda-recovery";
    {
        Runner runner(h.net, h.state, h.pacer, h.decisions, options);
        CHECK_EQ(runner.run(request.spec, run_id).items.size(), size_t(1));
    }
    State reopened(h.dir + "/state", true);
    Pacer pacer(reopened, 1, [&] { return h.clock; }, [&](double elapsed) { h.clock += elapsed; });
    Runner resumed(h.net, reopened, pacer, h.decisions, options);
    h.net.page("https://example.test/index", "<a href='/second'>Second</a>");
    h.net.page("https://example.test/second", "<article>Later evidence.</article>");
    CHECK(resumed.run(request.spec, run_id).items.empty());
    CHECK_EQ(h.net.count("https://example.test/second"), 0);
}

TEST(query_pagination_orders_pages_and_rejects_invalid_positions) {
    const std::string list = "https://paper.example.test/list";
    const std::vector<std::string> links = {list + "?page=3", list + "?page=2&page=9", list + "?page=2&lang=ja",
                                           list + "?page=-1", list + "?page=1x", list + "?page=9999999999999999999999"};
    CHECK_EQ(next_page(list, links, "ascending", "page"), links[2]);
    CHECK_EQ(next_page(list + "?page=3", links, "descending", "page"), links[2]);
    CHECK(next_page(list + "?page=1&page=3", links, "ascending", "page").empty());
    CHECK(next_page(list, links, "ascending").empty());
    CHECK_EQ(next_page(list + "/1", {list + "/3", list + "/2"}, "ascending"), list + "/2");
}

TEST(publisher_query_pagination_resumes_under_a_one_request_discovery_budget) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.publisher"
sources = ["web_news"]
hosts = ["paper.example.test"]
decision = "collect"
robots = "obey"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "publisher-query"
title = "Publisher query archive"
record_source = "web_news"
schedule = "0 0 * * *"
publisher_articles = true
[pace]
max_retries = 0
[publisher_limits]
max_discovery_requests = 1
max_articles = 1
[[sites]]
site_id = "paper"
hosts = ["paper.example.test"]
seeds = [{url = "https://paper.example.test/latest", kind = "list"}]
follow = ['^https://paper[.]example[.]test/story/[0-9]+$']
paginate = ['^https://paper[.]example[.]test/list\?']
stop = ['[?&]category=private']
paginate_query_parameter = "page"
max_pages_per_run = 1
backfill_pages_per_run = 1
[sites.extraction]
min_body_chars = 20
)");
    const std::string origin = "https://paper.example.test";
    const auto root = origin + "/latest";
    const auto effective = origin + "/list?page=1";
    const auto next = origin + "/list?page=2";
    h.net.page(origin + "/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(root, "", "text/html", 302);
    h.net.pages[root].headers["location"] = effective;
    h.net.page(effective, R"(<a href="/story/1">First</a><a href="/list?page=0">Earlier</a>
                              <a href="/list?page=2&amp;category=private">Private</a>
                              <a href="/list?page=3">Third</a><a href="/list?page=2">Next</a>)");
    h.net.page(origin + "/story/1", "<article><p>A synthetic article on the front page.</p></article>");
    h.net.page(origin + "/story/2", "<article><p>A synthetic article from the archive.</p></article>");
    h.net.page(next, "", "text/html", 503);
    auto run = h.run(spec);
    CHECK_EQ(run.items.size(), size_t(1));
    CHECK_EQ(h.state.cursor(spec.watch_id, "paper").value_or(""), next);
    CHECK_EQ(h.net.count(next), 0);
    CHECK(h.run(spec).items.empty());  // The capped run gives the next slot to the saved archive page.
    CHECK(h.run(spec).items.empty());  // The archive endpoint is temporarily unavailable.
    CHECK_EQ(h.net.count(next), 1);
    CHECK_EQ(h.state.cursor(spec.watch_id, "paper").value_or(""), next);
    const auto heads = h.net.count(root);
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(root), heads + 1);  // A refusal at the archive did not starve the listing head.
    h.net.page(next, R"(<a href="/story/2">Second</a>)");
    auto resumed = h.run(spec);
    CHECK_EQ(resumed.items.size(), size_t(1));
    if (!resumed.items.empty()) CHECK_EQ(resumed.items.front().str("item_id"), origin + "/story/2");
    CHECK_EQ(h.net.count(next), 2);
    CHECK(h.state.cursor(spec.watch_id, "paper").value_or("missing").empty());
    CHECK_EQ(h.net.count(origin + "/list?page=2&category=private"), 0);
    CHECK_EQ(h.net.count(origin + "/list?page=0"), 0);
    CHECK_EQ(h.net.count(origin + "/list?page=3"), 0);
}

TEST(publisher_round_keeps_spent_requests_when_the_process_reopens_state) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.publisher"
sources = ["web_news"]
hosts = ["paper.example.test"]
decision = "collect"
robots = "obey"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "publisher-recovery"
title = "Publisher recovery"
record_source = "web_news"
schedule = "0 0 * * *"
publisher_articles = true
[publisher_limits]
max_discovery_requests = 2
max_articles = 2
[[sites]]
site_id = "paper"
hosts = ["paper.example.test"]
seeds = [{url = "https://paper.example.test/first", kind = "feed"},
         {url = "https://paper.example.test/second", kind = "feed"},
         {url = "https://paper.example.test/direct", kind = "item"}]
[sites.extraction]
min_body_chars = 20
)");
    h.net.page("https://paper.example.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page("https://paper.example.test/first", "<rss><channel><item><link>/article</link></item></channel></rss>",
               "application/rss+xml");
    h.net.page("https://paper.example.test/second", "<rss><channel/></rss>", "application/rss+xml");
    h.net.page("https://paper.example.test/article", "<html><title>Article</title><article><p>Evidence published by the source.</p></article></html>");
    h.net.page("https://paper.example.test/direct", "<html><title>Direct</title><article><p>Another original publisher article.</p></article></html>");
    const std::string id = "reopened-publisher-round";
    const auto saved = R"({"run_id":"reopened-publisher-round","used":1,"first_site":"paper","last_site":"paper","finished":false,"deferred":false})";
    h.state.control_set("publisher_discovery_run", spec.watch_id, saved);
    h.state.control_set("publisher_article_run", spec.watch_id, saved);
    State reopened(h.dir + "/state", true);
    Pacer pacer(reopened, 1, [&] { return h.clock; }, [&](double elapsed) { h.clock += elapsed; });
    RunnerOptions options;
    options.site_workers = 1;
    options.resumable_run = true;
    Runner runner(h.net, reopened, pacer, h.decisions, options);
    auto result = runner.run(spec, id);
    CHECK_EQ(result.items.size(), size_t(1));
    CHECK_EQ(result.items.front().str("item_id"), std::string("https://paper.example.test/article"));
    CHECK_EQ(h.net.count("https://paper.example.test/first"), 1);
    CHECK_EQ(h.net.count("https://paper.example.test/second"), 0);
    CHECK_EQ(h.net.count("https://paper.example.test/direct"), 0);
    CHECK_EQ(result.receipt.find("publisher_budget")->integer("article_requests"), 2);
    CHECK_EQ(result.receipt.find("publisher_budget")->integer("discovery_requests"), 2);
    const auto calls = h.net.calls.size();
    CHECK(runner.run(spec, id).items.empty());
    CHECK_EQ(h.net.calls.size(), calls);
    auto next = runner.run(spec, "next-publisher-round");
    CHECK_EQ(next.items.size(), size_t(1));
    CHECK_EQ(next.items.front().str("item_id"), std::string("https://paper.example.test/direct"));
    CHECK_EQ(h.net.count("https://paper.example.test/second"), 1);
}

TEST(publisher_handoff_requests_link_evidence_once_and_resumes_conditional_reads) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.publisher"
sources = ["web_news"]
hosts = ["paper.example.test"]
decision = "collect"
robots = "obey"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "paper-handoff"
title = "Publisher handoff"
record_source = "web_news"
schedule = "0 0 * * *"
publisher_articles = true
[[sites]]
site_id = "paper"
hosts = ["paper.example.test"]
seeds = [
  {url = "https://paper.example.test/current", kind = "item"},
  {url = "https://paper.example.test/cached", kind = "item"},
  {url = "https://paper.example.test/plain", kind = "item"},
]
[sites.extraction]
min_body_chars = 20
)");
    const auto& site = spec.sites.front();
    const auto current = site.seeds[0].url, cached = site.seeds[1].url, plain = site.seeds[2].url;
    const std::string prefix = "<html lang='en'><head><title>Release</title></head><article><p>";
    const std::string body = "Original account and supporting material.";
    const std::string linked = prefix + "<a href='https://reference.example/report'>" + body + "</a></p></article>";
    h.net.page("https://paper.example.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(current, linked);
    h.net.page(cached, linked);
    h.net.page(plain, prefix + body + "</p></article>");

    auto baseline = spec;
    baseline.watch_id = "paper-baseline";
    CHECK_EQ(h.run(baseline).items.size(), size_t(3));
    auto seen = json::Value::object();
    for (const auto& url : {current, cached, plain}) {
        auto row = json::Value::object();
        row.set("version", 5);
        row.set("digest", publisher_legacy_digest(url, "Release", body, "en", "", ""));
        row.set("etag", "\"prior\"");
        seen.set(url, std::move(row));
    }
    auto snapshot = json::parse(R"({"schema":"ghimera.external-collector-state/1","day":"2026-12-09","cursor":{},"written_today":0})");
    snapshot.find("cursor")->set("seen", std::move(seen));
    import_publisher_state({spec}, json::dump(snapshot), &h.state, h.clock);
    const auto cached_key = publisher_item_key(site, cached);
    const auto old_digest = h.state.item(baseline.watch_id, cached_key)->content_sha256;
    // Emulate the previous build checkpointing its native digest without an outbox entry.
    h.state.save_item(spec.watch_id, cached_key, cached, cached, "\"prior\"", "", old_digest, 5, h.clock, false, false);
    h.state.stage_delivery("local", spec.record_source,
        R"([{"item_id":"https://paper.example.test/unrelated","watch":{"watch_id":"paper-handoff","site_id":"paper"}}])",
        1, "", "", "");

    auto validators = [&](const std::string& url) {
        const auto request = std::find_if(h.net.requests.rbegin(), h.net.requests.rend(),
                                          [&](const auto& row) { return row.url == url; });
        CHECK(request != h.net.requests.rend());
        return std::count_if(request->headers.begin(), request->headers.end(), [](const auto& header) {
            return header.first == "If-None-Match" || header.first == "If-Modified-Since";
        });
    };
    h.net.page(current, "", "text/html", 304);
    for (const auto& url : {cached, plain}) h.net.pages[url].headers["etag"] = "\"now\"";
    auto first = h.run(spec);
    CHECK_EQ(first.items.size(), size_t(1));
    CHECK_EQ(first.items.front().str("item_id"), cached);
    CHECK_EQ(first.items.front().integer("version"), 6);
    CHECK_EQ(h.state.item(spec.watch_id, publisher_item_key(site, plain))->version, 5);
    CHECK_EQ(validators(current), 0);
    CHECK_EQ(validators(cached), 0);
    CHECK_EQ(validators(plain), 0);
    CHECK_EQ(h.state.publisher_leads(spec.watch_id, site.site_id, 10).size(), size_t(1));

    h.net.page(current, linked);
    h.net.pages[current].headers["etag"] = "\"now\"";
    auto second = h.run(spec);
    CHECK_EQ(second.items.size(), size_t(1));
    CHECK_EQ(second.items.front().str("item_id"), current);
    CHECK_EQ(second.items.front().integer("version"), 6);
    const auto* links = second.items.front().find("watch")->find("links");
    CHECK_EQ(links->as_array().front().as_string(), std::string("https://reference.example/report"));
    CHECK_EQ(validators(current), 0);
    CHECK_EQ(validators(cached), 1);
    CHECK_EQ(validators(plain), 1);
    CHECK(h.state.publisher_leads(spec.watch_id, site.site_id, 10).empty());

    h.net.page(current, "", "text/html", 304);
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(validators(current), 1);
}

TEST(a_5ch_board_becomes_conversations_with_the_python_ids) {
    Harness h;
    h.net.page("https://forum.fivech.test/robots.txt", "User-agent: *\nDisallow: /test/\n", "text/plain");
    h.net.page("https://forum.fivech.test/fixture/subback.html", read_file(kFix + "/fivech_subback.html"));
    h.net.page("https://forum.fivech.test/test/read.cgi/fixture/1700000001/", read_file(kFix + "/fivech_thread.html"));
    Spec spec = load_spec_file(kFix + "/fivech_v2.toml");
    RunResult r = h.run(spec);
    auto threads = of_kind(r, "forum_thread");
    auto posts = of_kind(r, "forum_post");
    CHECK_EQ(threads.size(), size_t(1));
    CHECK_EQ(posts.size(), size_t(3));
    const json::Value& t = *threads[0];
    CHECK_EQ(t.str("item_id"), std::string("forum_web.fivech.e6e2b2cf25ed1dd6369dd455650aec02"));  // Python's id
    CHECK_EQ(t.integer("version"), 1);
    CHECK_EQ(t.str("url"), std::string("https://forum.fivech.test/test/read.cgi/fixture/1700000001/"));
    // the l50 list link was read as the whole thread, never the l50 view
    CHECK_EQ(h.net.count("https://forum.fivech.test/test/read.cgi/fixture/1700000001/l50"), 0);
    // robots disallowed /test/: rude mode let it through and the item says so
    CHECK_EQ(t.find("provenance")->str("robots"), std::string("robots_override:2026-11-07-watch-rude-mode:owner"));
    CHECK(starts_with(t.find("watch")->str("robots_reason"), "robots_override:2026-11-07-watch-rude-mode:owner:"));
    CHECK_EQ(t.find("provenance")->str("terms_decision_id"), std::string("test.5ch"));
    const json::Value& conv = *t.find("conversation");
    CHECK_EQ(conv.integer("post_count"), 3);
    CHECK(conv.find("complete")->as_bool());
    CHECK_EQ(conv.find("posts")->size(), size_t(3));
    CHECK(t.str("text").find(">>3 合成太郎 ◆AbCdEf12 ID:Zz99Yy88") != std::string::npos);
    // post 3 answers 1 and 2: its parent is post 1 and both are carried in its context
    const json::Value& p3 = *posts[2];
    CHECK_EQ(p3.str("item_id"), t.str("item_id") + ".p3");
    CHECK_EQ(p3.find("thread")->str("parent_id"), std::string("fixture/1700000001#1"));
    CHECK_EQ(p3.find("thread")->str("root_id"), std::string("fixture/1700000001#1"));
    CHECK_EQ(p3.find("context")->find("answered")->size(), size_t(2));
    CHECK_EQ(p3.find("context")->find("opening")->str("title"), std::string("【合成】港の工事の議論が続く"));
    CHECK_EQ(p3.find("author")->str("id"), std::string("trip:◆AbCdEf12"));
    const json::Value& p2 = *posts[1];
    CHECK(!p2.find("author")->has("name"));  // 名無し is nobody's name
    CHECK_EQ(p2.find("author")->str("id"), std::string("Qd3xP0aa@2026-12-09"));
    CHECK_EQ(posts[0]->find("thread")->str("post_kind"), std::string("thread_start"));
    for (const auto& it : r.items) check_item(it);
    CHECK_EQ(r.receipt.find("native")->integer("post_items"), 3);
    // the second listed thread is a 404 here: refused by name, the run goes on
    bool unavailable = false;
    for (const auto& x : r.receipt.find("refusals")->as_array()) unavailable |= x.str("reason") == "item_unavailable";
    CHECK(unavailable);
}

TEST(a_revisit_reads_only_new_posts_and_emits_a_whole_snapshot) {
    Harness h;
    h.net.page("https://forum.fivech.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.fivech.test/fixture/subback.html", read_file(kFix + "/fivech_subback.html"));
    h.net.page("https://forum.fivech.test/test/read.cgi/fixture/1700000001/", read_file(kFix + "/fivech_thread.html"));
    Spec spec = load_spec_file(kFix + "/fivech_v2.toml");
    const auto first = h.run(spec);
    const auto identity = of_kind(first, "forum_thread").front()->str("item_id");
    auto saved = h.state.post(identity, "1").value();
    auto old_post = json::parse(saved.payload);
    old_post.find("links")->push("tel:123");
    saved.payload = json::dump(old_post);
    h.state.save_post(identity, "1", saved, h.clock);
    h.clock += 1900;  // past the first revisit (1800 s)
    h.net.page("https://forum.fivech.test/test/read.cgi/fixture/1700000001/4-n", read_file(kFix + "/fivech_thread_4n.html"));
    RunResult r = h.run(spec);
    CHECK_EQ(h.net.count("https://forum.fivech.test/test/read.cgi/fixture/1700000001/4-n"), 1);
    CHECK_EQ(h.net.count("https://forum.fivech.test/test/read.cgi/fixture/1700000001/"), 1);  // the whole thread read once only
    auto threads = of_kind(r, "forum_thread");
    auto posts = of_kind(r, "forum_post");
    CHECK_EQ(threads.size(), size_t(1));
    CHECK_EQ(threads[0]->integer("version"), 2);
    const json::Value& conv = *threads[0]->find("conversation");
    CHECK_EQ(conv.integer("post_count"), 5);              // a whole snapshot, not the delta
    const auto* opener_links = conv.find("posts")->as_array().front().find("links");
    CHECK_EQ(opener_links->size(), size_t(1));
    CHECK_EQ(opener_links->as_array().front().as_string(), std::string("https://example.invalid/article/1"));
    CHECK_EQ(threads[0]->find("watch")->find("links")->size(), size_t(1));
    CHECK_EQ(conv.find("growth")->integer("new_from"), 4);
    CHECK_EQ(conv.find("growth")->integer("previous_version"), 1);
    CHECK_EQ(posts.size(), size_t(2));                     // only the new posts become post items
    CHECK_EQ(posts[0]->str("item_id"), threads[0]->str("item_id") + ".p4");
    CHECK_EQ(posts[1]->find("context")->integer("conversation_version"), 2);
    // post 5 answers posts 2 and 3, read in an earlier version: their text travels with it
    CHECK_EQ(posts[1]->find("context")->find("answered")->size(), size_t(2));
    CHECK(posts[1]->find("context")->find("answered")->as_array()[1].str("text").find("それはない") != std::string::npos);
    // a third run before the next revisit age asks for nothing
    h.clock += 60;
    size_t before = h.net.calls.size();
    RunResult quiet = h.run(spec);
    CHECK(quiet.items.empty());
    CHECK_EQ(h.net.calls.size() - before, size_t(1));  // the list page only (robots cached)
}

namespace {
const std::string kBoard = "https://forum.fivech.test/fixture/subback.html";
const std::string kThread = "https://forum.fivech.test/test/read.cgi/fixture/1700000001/";

// The fixture board with one thread showing this many posts.
std::string board_showing(int posts) {
    return "<html><head><meta charset=\"UTF-8\"><base href=\"/test/read.cgi/fixture/\"></head><body>"
           "<a href=\"1700000001/l50\">1: 【合成】港の工事の議論が続く (3)  (" + std::to_string(posts) + ")</a></body></html>";
}

std::string whole_thread_of_five() {
    const auto head = read_file(kFix + "/fivech_thread.html");
    const auto tail = read_file(kFix + "/fivech_thread_4n.html");
    const auto first = tail.find("<div id=\"4\"");
    return replace_all(head, "</body>", tail.substr(first, tail.find("</body>") - first) + "</body>");
}

Spec growth_spec(const std::string& more = "follow_growth_seconds = 3600\n") {
    return load_spec_toml(read_file(kFix + "/fivech_v2.toml") + "\n" + more);
}

void growth_board(Harness& h, int posts) {
    h.net.page("https://forum.fivech.test/robots.txt", "", "text/plain", 404);
    h.net.page(kBoard, board_showing(posts));
    h.net.page(kThread, read_file(kFix + "/fivech_thread.html"));
    const auto tail = read_file(kFix + "/fivech_thread_4n.html");  // a tail with nothing new
    h.net.page(kThread + "4-n", tail.substr(0, tail.find("<div id=\"4\"")) + "</body></html>");
}
}  // namespace

TEST(a_5ch_thread_that_grows_after_its_last_revisit_is_read_again) {
    Harness h;
    growth_board(h, 3);
    const auto spec = growth_spec();
    CHECK_EQ(of_kind(h.run(spec), "forum_post").size(), size_t(3));
    for (int i = 0; i < 2; ++i) { h.clock += 3700; CHECK(h.run(spec).items.empty()); }  // both revisits spent
    const auto reads = h.net.count(kThread) + h.net.count(kThread + "4-n");
    h.clock += 90'000;
    CHECK(h.run(spec).items.empty());  // the count did not move: nothing is asked
    CHECK_EQ(h.net.count(kThread) + h.net.count(kThread + "4-n"), reads);

    h.net.page(kBoard, board_showing(5));
    h.net.page(kThread + "4-n", read_file(kFix + "/fivech_thread_4n.html"));
    const auto grown = h.run(spec);
    const auto posts = of_kind(grown, "forum_post");
    CHECK_EQ(posts.size(), size_t(2));
    CHECK_EQ(posts[0]->find("context")->integer("n"), 4);
    CHECK_EQ(of_kind(grown, "forum_thread").front()->find("conversation")->integer("post_count"), 5);
    CHECK_EQ(grown.receipt.find("sites")->find("5ch.fixture")->integer("growth_reads"), 1);
    for (const auto& item : grown.items) check_item(item);
    const auto after = h.net.count(kThread) + h.net.count(kThread + "4-n");
    h.clock += 90'000;
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(kThread) + h.net.count(kThread + "4-n") + h.net.count(kThread + "6-n"), after);
}

TEST(forum_growth_retains_only_the_oldest_eligible_reads_across_batches) {
    Harness h;
    growth_board(h, 3);
    auto spec = growth_spec("follow_growth_seconds = 3600\ngrowth_reads_per_run = 2\n");
    spec.sites.front().revisit_after_seconds.clear();
    const auto& site = spec.sites.front();
    const auto url = [](int i) { return "https://forum.fivech.test/test/read.cgi/fixture/" + std::to_string(1800000000 + i) + "/"; };
    const auto key = [&](int i) { return page_item_key(spec, site, url(i)); };
    const auto scope = "forum_growth:" + spec.watch_id;
    h.state.transaction([&] {
        for (int i = 0; i < 1503; ++i) {
            const auto name = key(i);
            h.state.save_item(spec.watch_id, name, name, url(i), "", "", "digest", 1, h.clock - 90000 - i / 3, true, false);
            h.state.control_set(scope, name, "{\"listed\":4,\"url\":\"" + url(i) + "\"}");
        }
        h.state.control_set(scope, site.site_id + ":orphan", "{}");
    });
    for (int i = 1496; i < 1503; ++i) h.net.page(url(i), "", "text/html", 503);
    const auto attempted = [&](int i) {
        return json::parse(h.state.control_get(scope, key(i)).value()).has("attempted_at");
    };
    h.run(spec);
    CHECK(!h.state.control_get(scope, site.site_id + ":orphan"));
    CHECK(attempted(1500) && attempted(1501) && !attempted(1502));
    h.run(spec);
    CHECK(attempted(1502) && attempted(1497) && !attempted(1498));
}

TEST(growth_is_left_alone_unless_the_recipe_asks_for_it) {
    Harness h;
    growth_board(h, 3);
    const auto spec = growth_spec("");
    CHECK_EQ(spec.digest, load_spec_file(kFix + "/fivech_v2.toml").digest);
    h.run(spec);
    for (int i = 0; i < 2; ++i) { h.clock += 3700; h.run(spec); }
    const auto reads = h.net.count(kThread) + h.net.count(kThread + "4-n");
    h.clock += 90'000;
    h.net.page(kBoard, board_showing(5));
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(kThread) + h.net.count(kThread + "4-n"), reads);
    CHECK(h.state.control_list("forum_growth:fivech").empty());
    CHECK(h.state.control_list("forum_listed:fivech").empty());
}

TEST(a_thread_known_before_posts_were_kept_delivers_only_its_growth) {
    Harness h;
    growth_board(h, 3);
    const auto spec = growth_spec();
    const std::string key = "5ch.fixture:fixture/1700000001";
    const auto identity = item_identity(spec, key);
    h.state.save_item("fivech", key, identity, kThread, "", "", "imported", 4, h.clock - 900'000, true, true);
    h.state.finish_revisits("fivech", key, 2);
    CHECK(h.run(spec).items.empty());  // the first count is where its growth starts
    CHECK_EQ(h.net.count(kThread), 0);
    h.clock += 600;
    h.net.page(kBoard, board_showing(5));
    h.net.page(kThread, whole_thread_of_five());
    const auto grown = h.run(spec);
    const auto posts = of_kind(grown, "forum_post");
    CHECK_EQ(posts.size(), size_t(2));
    CHECK_EQ(posts[0]->str("item_id"), identity + ".p4");
    CHECK_EQ(posts[1]->str("item_id"), identity + ".p5");
    CHECK_EQ(posts[1]->integer("version"), 1);
    // posts it answers were not delivered, but their text travels with it
    CHECK_EQ(posts[1]->find("context")->find("answered")->size(), size_t(2));
    const auto* thread = of_kind(grown, "forum_thread").front();
    CHECK_EQ(thread->str("item_id"), identity);
    CHECK_EQ(thread->integer("version"), 5);
    CHECK(thread->find("conversation")->find("complete")->as_bool());
    for (const auto& item : grown.items) check_item(item);
    CHECK(h.state.has_numbered_posts_through(identity, 5));  // later growth reads only the tail
    h.clock += 90'000;
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(kThread), 1);
}

TEST(growth_reads_wait_for_the_interval_and_stop_at_a_count_that_never_arrives) {
    Harness h;
    growth_board(h, 3);
    const auto spec = growth_spec();
    h.run(spec);
    for (int i = 0; i < 2; ++i) { h.clock += 3700; h.run(spec); }
    const auto total = [&] { return h.net.count(kThread) + h.net.count(kThread + "4-n"); };
    const auto reads = total();
    h.net.page(kBoard, board_showing(9));  // the board claims more than the thread gives
    h.net.page(kThread + "4-n", read_file(kFix + "/fivech_thread_4n.html"));
    h.clock += 600;
    CHECK(h.run(spec).items.empty());  // read ten minutes ago
    CHECK_EQ(total(), reads);
    h.clock += 3600;                   // the unchanged list still has the growth queued
    CHECK_EQ(of_kind(h.run(spec), "forum_post").size(), size_t(2));
    CHECK_EQ(total(), reads + 1);
    h.net.page(kBoard, board_showing(9) + " ");
    h.clock += 90'000;
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(total() + h.net.count(kThread + "6-n"), reads + 1);
}

TEST(a_failed_growth_read_keeps_its_place_without_retrying_every_run) {
    Harness h;
    growth_board(h, 3);
    const auto spec = growth_spec();
    h.run(spec);
    for (int i = 0; i < 2; ++i) { h.clock += 3700; h.run(spec); }
    h.net.page(kBoard, board_showing(5));
    h.net.page(kThread + "4-n", "", "text/html", 404);
    const auto tails = h.net.count(kThread + "4-n");
    h.clock += 90'000;
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(kThread + "4-n"), tails + 1);
    const auto whole = h.net.count(kThread);
    h.clock += 600;
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(kThread), whole);
    h.net.page(kThread, whole_thread_of_five());
    h.clock += 3600;
    CHECK_EQ(of_kind(h.run(spec), "forum_post").size(), size_t(2));
    CHECK_EQ(h.net.count(kThread), whole + 1);
    CHECK(h.state.control_list("forum_growth:fivech").empty());
}

TEST(growth_settings_need_a_board_that_counts_posts) {
    CHECK_THROWS(growth_spec("growth_reads_per_run = 5\n"));
    CHECK_THROWS(growth_spec("follow_growth_seconds = 60\n"));
    CHECK(growth_spec().digest != growth_spec("").digest);
    CHECK_THROWS(load_spec_toml(replace_all(read_file(kFix + "/fivech_v2.toml"), "\"5ch\"", "\"ptt\"") +
                                "\nfollow_growth_seconds = 3600\n"));
}

TEST(a_5ch_cross_thread_quote_revises_the_reply_without_inventing_a_local_edge) {
    Harness h;
    const std::string url = "https://forum.fivech.test/test/read.cgi/fixture/1700000001/";
    const auto html = read_file(kFix + "/fivech_thread.html");
    const auto beginning = html.find("<div id=\"3\"");
    CHECK(beginning != std::string::npos);
    const auto spec = load_spec_toml(read_file(kFix + "/fivech_v2.toml") + "\nincremental = false\n");
    h.net.page("https://forum.fivech.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.fivech.test/fixture/subback.html", read_file(kFix + "/fivech_subback.html"));
    h.net.page(url, html);
    const auto initial = h.run(spec);
    const auto initial_posts = of_kind(initial, "forum_post");
    CHECK_EQ(initial_posts.size(), size_t(3));
    CHECK_EQ(initial_posts.back()->find("thread")->str("parent_id"), std::string("fixture/1700000001#1"));
    const auto crossed = replace_all(html.substr(beginning), "/1700000001/1#1", "/1700000002#9");
    h.net.page(url, html.substr(0, beginning) + crossed);
    h.clock += 1900;
    const auto changed = h.run(spec);
    const auto posts = of_kind(changed, "forum_post");
    CHECK_EQ(posts.size(), size_t(1));
    const auto& post = *posts.front();
    CHECK_EQ(post.str("item_id"), initial_posts.back()->str("item_id"));
    CHECK_EQ(post.str("text"), initial_posts.back()->str("text"));
    CHECK_EQ(post.integer("version"), 2);
    CHECK_EQ(post.find("thread")->str("parent_id"), std::string("fixture/1700000001#2"));
    CHECK_EQ(post.find("thread")->str("quoted_id"), std::string("fixture/1700000002#9"));
    CHECK_EQ(post.find("context")->find("replies_to")->size(), size_t(1));
    CHECK_EQ(post.find("watch")->find("links")->as_array().front().as_string(),
             std::string("https://forum.fivech.test/test/read.cgi/fixture/1700000002#9"));
    CHECK_EQ(post.find("provider_record")->str("quoted_thread_item_id"),
             item_identity(spec, "5ch.fixture:fixture/1700000002"));
    check_item(post);
    h.clock += 1900;
    CHECK(h.run(spec).items.empty());
}

TEST(a_partial_5ch_thread_retains_unseen_reply_targets_and_recovers_the_opener) {
    Harness h;
    const std::string url = "https://forum.fivech.test/test/read.cgi/fixture/1700000001/";
    const auto full = read_file(kFix + "/fivech_thread.html");
    const auto first = full.find("<div id=\"1\"");
    const auto second = full.find("<div id=\"2\"");
    CHECK(first < second && second != std::string::npos);
    const auto partial = replace_all(full.substr(0, first) + full.substr(second), "</body>",
                                     "<p>過去ログ倉庫に格納されています</p></body>");
    h.net.page("https://forum.fivech.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.fivech.test/fixture/subback.html", read_file(kFix + "/fivech_subback.html"));
    h.net.page(url, partial);
    const auto spec = load_spec_file(kFix + "/fivech_v2.toml");
    const auto initial = h.run(spec);
    const auto summaries = of_kind(initial, "forum_thread");
    const auto posts = of_kind(initial, "forum_post");
    CHECK_EQ(summaries.size(), size_t(1));
    CHECK_EQ(posts.size(), size_t(2));
    const auto identity = summaries.front()->str("item_id");
    const std::string opener = "fixture/1700000001#1";
    CHECK_EQ(summaries.front()->find("thread")->str("root_id"), opener);
    CHECK(!summaries.front()->find("thread")->has("post_id"));
    CHECK(!summaries.front()->has("author"));
    CHECK(!summaries.front()->find("watch")->has("links"));
    CHECK(!summaries.front()->find("conversation")->find("complete")->as_bool());
    CHECK(summaries.front()->find("conversation")->find("closed")->as_bool());
    CHECK_EQ(posts.front()->str("item_id"), identity + ".p2");
    CHECK_EQ(posts.front()->find("thread")->str("post_kind"), std::string("reply"));
    CHECK_EQ(posts.front()->find("thread")->str("parent_id"), opener);
    CHECK_EQ(posts.front()->find("thread")->str("root_id"), opener);
    CHECK_EQ(posts.front()->find("context")->find("answered")->size(), size_t(0));
    CHECK(!posts.front()->find("context")->has("opening"));
    for (const auto& item : initial.items) check_item(item);

    // A checkpoint from before parent IDs were emitted for unseen posts.
    h.state.control_set("forum_projection", identity, "");
    h.clock += 1900;
    const auto repair = h.run(spec);
    const auto repaired_posts = of_kind(repair, "forum_post");
    CHECK_EQ(repaired_posts.size(), size_t(2));
    CHECK_EQ(repaired_posts.front()->str("item_id"), identity + ".p2");
    CHECK_EQ(repaired_posts.front()->integer("version"), 2);
    CHECK_EQ(repaired_posts.front()->find("thread")->str("parent_id"), opener);
    CHECK(h.state.control_get("forum_projection", identity) == "1");

    h.clock += 1900;
    h.net.page(url, full);
    const auto recovered = h.run(spec);
    const auto recovered_summaries = of_kind(recovered, "forum_thread");
    const auto recovered_posts = of_kind(recovered, "forum_post");
    CHECK_EQ(h.net.count(url), 3);
    CHECK_EQ(h.net.count(url + "4-n"), 0);
    CHECK_EQ(recovered_summaries.size(), size_t(1));
    CHECK_EQ(recovered_summaries.front()->str("item_id"), identity);
    CHECK_EQ(recovered_summaries.front()->find("thread")->str("post_id"), opener);
    CHECK(recovered_summaries.front()->find("conversation")->find("complete")->as_bool());
    CHECK_EQ(recovered_posts.size(), size_t(3));
    CHECK_EQ(recovered_posts.front()->str("item_id"), identity + ".p1");
    CHECK_EQ(recovered_posts.front()->integer("version"), 1);
    CHECK_EQ(recovered_posts[1]->str("item_id"), identity + ".p2");
    CHECK_EQ(recovered_posts[1]->integer("version"), 3);
    CHECK_EQ(recovered_posts[1]->find("context")->find("answered")->as_array().front().integer("n"), 1);
    CHECK_EQ(recovered_posts[2]->str("item_id"), identity + ".p3");
    CHECK_EQ(recovered_posts[2]->integer("version"), 3);
    CHECK_EQ(recovered_posts[2]->find("context")->find("answered")->size(), size_t(2));
    const auto reads = h.net.count(url);
    h.clock += 1900;
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(url), reads);
}

TEST(discovery_checkpoints_wait_until_capped_candidates_are_processed) {
    Harness h;
    h.net.page("https://forum.fivech.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.fivech.test/fixture/subback.html", read_file(kFix + "/fivech_subback.html"));
    const auto body = read_file(kFix + "/fivech_thread.html");
    h.net.page("https://forum.fivech.test/test/read.cgi/fixture/1700000001/", body);
    h.net.page("https://forum.fivech.test/test/read.cgi/fixture/1700000002/", body);
    Spec spec = load_spec_file(kFix + "/fivech_v2.toml");
    spec.sites[0].max_items_per_run = 1;
    auto first = h.run(spec);
    CHECK_EQ(of_kind(first, "forum_thread").size(), size_t(1));
    auto second = h.run(spec);
    CHECK_EQ(of_kind(second, "forum_thread").size(), size_t(1));
    CHECK(of_kind(first, "forum_thread")[0]->str("item_id") !=
          of_kind(second, "forum_thread")[0]->str("item_id"));
    auto third = h.run(spec);
    CHECK(third.items.empty());
}

TEST(changed_feed_dates_refresh_articles_with_unchanged_etags) {
    for (const std::string mode : {"plain", "mixed", "publisher"}) {
        const bool publisher = mode == "publisher";
        Harness h;
        h.decisions.load_toml(R"TOML(schema = "ghimera.decisions/1"
[[decision]]
id = "test.publication-date"
sources = ["outlet_fetch", "web_news"]
hosts = ["press.example.test"]
decision = "collect"
robots = "obey"
)TOML");
        const std::string host = "https://press.example.test";
        const std::string feed = host + "/news", plain = host + "/story/plain", dated = host + "/story/dated";
        const std::string early = "2026-12-05T08:30:00+00:00";
        const std::string changed = "2026-12-06T08:30:00+00:00";
        const std::string newest = mode == "mixed" ? "2026-12-07T08:30:00+00:00" : changed;
        const std::string publisher_date = "2026-12-04T03:00:00+00:00";
        const auto recipe = std::string(R"TOML(schema = "ghimera.watch/2"
watch_id = "publication-dates"
record_source = ")TOML") + (publisher ? "web_news" : "outlet_fetch") + R"TOML("
title = "Publication dates from a feed"
schedule = "0 * * * *"
)TOML" + (publisher ? "publisher_articles = true\n" : "") + R"TOML(
[[sites]]
site_id = "news"
hosts = ["press.example.test"]
follow = ['/story/']
[[sites.seeds]]
kind = "feed"
url = "https://press.example.test/news"
)TOML" + (mode == "mixed" ? R"TOML(
[[sites.seeds]]
kind = "index"
url = "https://press.example.test/archive"
index_pointer_pattern = '[.]idx$'
index_url_column = 0
index_files_per_run = 1
)TOML" : "") + R"TOML(
[sites.extraction]
language = "en"
body = ["article"]
min_body_chars = 1
)TOML";
        const auto spec = load_spec_toml(recipe);
        const auto publish_feed = [&](const std::string& date, const std::string& etag) {
            const auto item = [&](const std::string& url) {
                return "<entry><title>Headline</title><link href=\"" + url +
                    "\"/><published>" + date + "</published></entry>";
            };
            h.net.page(feed, "<feed>" + item(plain) + item(dated) + "</feed>", "application/atom+xml");
            h.net.pages[feed].headers["etag"] = etag;
        };
        h.net.page(host + "/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
        h.net.page(host + "/archive", "", "text/plain");
        h.net.page(plain, "<article><h1>Plain</h1><p>Source <a href='/source'>evidence</a>.</p></article>");
        h.net.page(dated, "<meta property='article:published_time' content='" + publisher_date +
                            "'><article><h1>Dated</h1><p>Content with a page publication date.</p></article>");
        for (const auto& url : {plain, dated}) {
            h.net.pages[url].headers["etag"] = "\"stable\"";
            h.net.revalidate.insert(url);
        }
        publish_feed(early, "\"first\"");
        const auto initial = h.run(spec);
        if (initial.items.size() != 2) throw std::runtime_error(mode + ": " + json::dump(initial.receipt));
        CHECK_EQ(initial.items.front().str("published_at"), early);
        CHECK_EQ(initial.items.back().str("published_at"), publisher_date);

        publish_feed(changed, "\"corrected\"");
        h.net.pages[plain].status = 304; // Even a cache that ignores the request conditions must not settle the update.
        const auto unexpected = h.run(spec);
        CHECK(unexpected.items.empty());
        CHECK_EQ(h.net.count(plain), 2);
        h.net.pages[plain].status = 200;
        if (mode == "mixed") publish_feed(newest, "\"corrected-again\"");
        const auto corrected = h.run(spec);
        const auto& item = corrected.items.at(0);
        CHECK_EQ(corrected.items.size(), size_t{1});
        CHECK_EQ(item.str("url"), plain);
        CHECK_EQ(item.str("item_id"), initial.items.front().str("item_id"));
        CHECK_EQ(item.integer("version"), 2);
        CHECK_EQ(item.str("published_at"), newest);
        CHECK_EQ(item.find("watch")->str("body_sha256"), initial.items.front().find("watch")->str("body_sha256"));
        CHECK_EQ(item.find("watch")->find("links")->as_array().at(0).as_string(), host + "/source");
        const auto before_repeat = h.net.count(plain);
        CHECK(h.run(spec).items.empty());
        CHECK_EQ(h.net.count(plain), before_repeat);
    }
}

TEST(a_ptt_page_watch_keeps_the_python_id_and_obeys_robots) {
    Harness h;
    h.net.page("https://forum.ptt.test/robots.txt", "User-agent: *\nContent-Signal: search=yes,ai-train=no,use=reference\nAllow: /\n", "text/plain");
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html", read_file(kFix + "/ptt_article.html"));
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    const json::Value& it = r.items[0];
    CHECK_EQ(it.str("item_id"), std::string("ptt.ptt.61bf9af24feb23587ce25327916a6c53"));  // Python's id
    CHECK_EQ(it.find("provenance")->str("robots"), std::string("allowed"));
    CHECK_EQ(it.find("watch")->str("content_signal"), std::string("search=yes,ai-train=no,use=reference"));
    CHECK_EQ(it.find("watch")->str("spec_sha256"), std::string("286dfd5d1cc13f8eccc412cc4028b4bf8bb85cf6ac6e2be63c9ad5257f1235e8"));
    CHECK(it.str("text").find("203.0.113.7") == std::string::npos);
    CHECK_EQ(it.str("published_at"), std::string("2026-12-31T23:50:00+08:00"));
    // the age-gate cookie went to the configured forum and nowhere else
    bool cookie = false;
    for (const auto& req : h.net.requests)
        for (const auto& c : req.cookies) cookie |= c.first == "over18";
    CHECK(cookie);
    check_item(it);
    // the list page did not change: nothing is fetched again and nothing is emitted
    h.clock += 120;
    RunResult again = h.run(spec);
    CHECK(again.items.empty());
    // the revisit age passed: the page is read again, is the same, and emits nothing
    h.clock += 3600;
    int reads = h.net.count("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html");
    RunResult revisit = h.run(spec);
    CHECK_EQ(h.net.count("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html"), reads + 1);
    CHECK(revisit.items.empty());
    CHECK_EQ(revisit.receipt.integer("items_unchanged"), 1);
}

TEST(robots_are_obeyed_where_the_decision_says_obey) {
    Harness h;
    h.net.page("https://forum.ptt.test/robots.txt", "User-agent: *\nDisallow: /bbs/\n", "text/plain");
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    CHECK(r.items.empty());
    CHECK_EQ(h.net.count("https://forum.ptt.test/bbs/FixtureBoard/index.html"), 0);
    CHECK_EQ(r.receipt.find("refusals")->as_array().at(0).str("reason"), std::string("robots_disallowed"));
}

TEST(ptt_missing_revisit_uses_the_recipe_cadence_without_consuming_the_revisit) {
    Harness h;
    const auto spec = load_spec_file(kFix + "/ptt_v2.toml");
    const std::string board = "https://forum.ptt.test/bbs/FixtureBoard/index.html";
    const std::string article = "https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html";
    const std::string fresh = "https://forum.ptt.test/bbs/FixtureBoard/M.1798000001.A.DEF.html";
    const auto listing = read_file(kFix + "/ptt_index.html");
    const auto body = read_file(kFix + "/ptt_article.html");
    h.net.page("https://forum.ptt.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(board, listing);
    h.net.page(article, body);
    CHECK(!h.run(spec).items.empty());
    const auto key = item_key(spec.sites.front(), article);
    const auto initial = h.state.item(spec.watch_id, key);
    CHECK(initial && initial->revisits == 0);

    h.clock += 3601;
    h.net.page(article, "", "text/html", 404);
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(article), 2);
    const auto retry_start = h.clock;

    h.clock += 600;
    h.net.page(board, replace_all(listing, "</body>", "<a href='" + fresh + "'>New article</a></body>"));
    h.net.page(fresh, body);
    h.net.page(article, body);
    const auto while_waiting = h.run(spec);
    CHECK(!while_waiting.items.empty());
    CHECK_EQ(h.net.count(fresh), 1);
    CHECK_EQ(h.net.count(article), 2);
    CHECK_EQ(h.state.item(spec.watch_id, key)->revisits, 0);

    h.clock = retry_start + 3601;
    h.run(spec);
    CHECK_EQ(h.net.count(article), 3);
    const auto recovered = h.state.item(spec.watch_id, key);
    CHECK(recovered && recovered->item_id == initial->item_id);
    CHECK_EQ(recovered->revisits, 1);
}

TEST(no_decision_no_fetch_not_even_robots) {
    Harness h;
    std::string text = replace_all(read_file(kFix + "/ptt_v1.toml"), "forum.ptt.test", "www.undecided.example");
    text = replace_all(text, "forum\\.ptt\\.test", "www\\.undecided\\.example");
    Spec spec = load_spec_toml(text);
    RunResult r = h.run(spec);
    CHECK(h.net.calls.empty());
    CHECK_EQ(r.receipt.find("refusals")->as_array().at(0).str("reason"), std::string("terms_undecided"));
}

TEST(a_block_is_recorded_and_held_never_bypassed) {
    Harness h;
    h.net.page("https://forum.ptt.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", "<title>Just a moment...</title>", "text/html", 403);
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    bool blocked = false;
    for (const auto& x : r.receipt.find("refusals")->as_array()) blocked |= x.str("reason") == "blocked";
    CHECK(blocked);
    h.clock += 600;
    size_t before = h.net.calls.size();
    h.run(spec);
    CHECK_EQ(h.net.calls.size(), before);  // the host is held: not asked again inside the hold
    const auto cooldown = h.state.host("forum.ptt.test").cooldown_until;
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html",
               "<article><h1>Verification tutorial</h1><pre><code>cf-turnstile</code></pre></article>");
    h.clock = cooldown + 1;
    const auto recovered = h.run(spec);
    CHECK_EQ(recovered.items.size(), size_t(1));
    CHECK(recovered.items[0].str("text").find("cf-turnstile") != std::string::npos);
    CHECK(h.state.host("forum.ptt.test").blocked_reason.empty());
}

TEST(a_throttle_cools_the_host_and_the_run_moves_on) {
    Harness h;
    h.net.page("https://forum.ptt.test/robots.txt", "", "text/plain", 404);
    Response r429;
    r429.status = 429;
    r429.headers["retry-after"] = "7200";
    r429.headers["content-type"] = "text/html";
    h.net.pages["https://forum.ptt.test/bbs/FixtureBoard/index.html"] = r429;
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    bool deferred_or_throttled = false;
    for (const auto& x : r.receipt.find("refusals")->as_array())
        deferred_or_throttled |= x.str("reason") == "throttled" || x.str("reason") == "deferred";
    CHECK(deferred_or_throttled);
    CHECK(h.state.host("forum.ptt.test").cooldown_until >= h.clock + 7000);  // the Retry-After deadline is persisted
}

TEST(bbs_articles_on_a_new_watch_use_local_author_scope_and_keep_versions) {
    Harness h;
    h.net.page("https://forum.ptt.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html", read_file(kFix + "/ptt_article.html"));
    auto text = read_file(kFix + "/ptt_v2.toml");
    text = replace_all(text, "watch_id = \"ptt\"", "watch_id = \"local_board\"");
    text = replace_all(text, "dialect = \"ptt\"", "dialect = \"bbs_article\"");
    text.erase(text.find("cookies = "), text.find("[sites.extraction]") - text.find("cookies = "));
    const auto spec = load_spec_toml(text);
    auto first = h.run(spec, true);
    CHECK_EQ(first.items.size(), size_t(5));
    CHECK_EQ(first.items.at(0).find("conversation")->str("platform"), "bbs_article");
    CHECK_EQ(first.items.at(2).find("author")->str("scope"), "forum.ptt.test");
    for (const auto& row : first.items) {
        check_item(row);
        CHECK(!row.find("provider_record")->has("ptt_origin"));
    }
    h.clock += 3700;
    CHECK(h.run(load_spec_toml(text), true).items.empty());
}

TEST(public_archive_diagnostics_identify_the_configured_reader) {
    Harness h;
    h.decisions = Decisions{};
    h.decisions.load_toml(R"(schema="ghimera.decisions/1"
[[decision]]
id="public"
sources=["forum_web"]
hosts=["bulletin.example.test"]
decision="collect"
ua="declared"
robots="obey"
)");
    const auto spec = load_spec_toml(R"(schema="ghimera.watch/2"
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
[sites.message_rows]
row="article"
id_attribute="data-id"
body=".body"
next=".next"
)");
    h.net.page("https://bulletin.example.test/robots.txt", "", "text/plain", 404);
    const std::string page = "https://bulletin.example.test/news/one";
    const auto refuse = [&](const std::string& body, const std::string& type, const std::string& reason) {
        h.net.page(page, body, type);
        const auto result = h.run(spec);
        CHECK(result.items.empty());
        const auto& refusals = result.receipt.find("refusals")->as_array();
        CHECK_EQ(refusals.size(),size_t(1));
        if (!refusals.empty()) CHECK_EQ(refusals.front().str("reason"),reason);
    };
    refuse("{}", "application/json","public_message_html_required");
    refuse("<html><body>No rows</body></html>", "text/html", "public_message_rows_missing");
}

TEST(board_conversation_and_posts_record_the_user_agent_that_was_sent) {
    Harness h;
    h.decisions = Decisions{};
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.ptt"
sources = ["ptt"]
hosts = ["forum.ptt.test"]
decision = "collect"
robots = "obey"
ua = "declared"
)");
    h.net.page("https://forum.ptt.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html", read_file(kFix + "/ptt_article.html"));
    const auto spec = load_spec_toml(replace_all(read_file(kFix + "/ptt_v2.toml"), "[[sites]]",
                                                 "[[sites]]\nuser_agent = \"Overridden in recorded decision\""));
    const auto result = h.run(spec);
    CHECK_EQ(result.items.size(), size_t(5));
    CHECK(!h.net.requests.empty());
    CHECK(h.net.requests.back().declared_ua);
    for (const auto& item : result.items) {
        CHECK_EQ(item.find("provenance")->str("user_agent"), declared_user_agent());
        CHECK_EQ(item.find("watch")->str("impersonation"), std::string("none"));
        CHECK_EQ(item.find("provenance")->str("terms_decision_id"), std::string("test.ptt"));
    }
}

TEST(a_ptt_conversation_on_the_native_core) {
    Harness h;
    h.net.page("https://forum.ptt.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html", read_file(kFix + "/ptt_article.html"));
    Spec spec = load_spec_file(kFix + "/ptt_v2.toml");
    RunResult r = h.run(spec);
    auto threads = of_kind(r, "forum_post");  // the PTT spec's item_kind for the article
    CHECK(!r.items.empty());
    const json::Value& conv_item = r.items[0];
    CHECK_EQ(conv_item.str("item_id"), std::string("ptt.ptt.61bf9af24feb23587ce25327916a6c53"));  // same id as the page watch
    const json::Value& conv = *conv_item.find("conversation");
    CHECK_EQ(conv.integer("post_count"), 4);
    CHECK_EQ(conv.find("answers")->str("quoted_author"), std::string("synth00"));
    CHECK_EQ(r.items.size(), size_t(5));  // the conversation, the article as post 0, three pushes
    const json::Value& push = r.items[2];
    CHECK_EQ(push.find("thread")->str("post_kind"), std::string("comment"));
    CHECK_EQ(push.find("author")->str("id"), std::string("pusherA"));
    CHECK_EQ(push.find("author")->str("scope"), std::string("ptt.cc"));
    for (const auto& it : r.items) {
        check_item(it);
        CHECK(json::dump(it).find("198.51.100.4") == std::string::npos);
        CHECK(json::dump(it).find("203.0.113.7") == std::string::npos);
    }
    // a new push on revisit: one new post item, the conversation's next version
    h.clock += 3700;
    std::string html = read_file(kFix + "/ptt_article.html");
    html = replace_all(html, "</div></body>",
                       "<div class=\"push\"><span class=\"hl push-tag\">推 </span><span class=\"f3 hl push-userid\">pusherC</span>"
                       "<span class=\"f3 push-content\">: 新的</span><span class=\"push-ipdatetime\"> 01/01 01:00\n</span></div></div></body>");
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html", html);
    RunResult r2 = h.run(spec);
    CHECK_EQ(r2.items.size(), size_t(2));
    CHECK_EQ(r2.items[0].integer("version"), 2);
    CHECK_EQ(r2.items[1].find("author")->str("id"), std::string("pusherC"));
}

TEST(ptt_origin_evidence_uses_the_private_carrier_and_stable_post_ids) {
    Harness h;
    const std::string url = "https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html";
    h.net.page("https://forum.ptt.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    std::string article = read_file(kFix + "/ptt_article.html");
    article = replace_all(article, "198.51.100.4", "2001:db8::4");
    h.net.page(url, article);
    auto spec = load_spec_toml(read_file(kFix + "/ptt_v2.toml") + "\nretain_origin_evidence = true\n");
    const auto ordinary = h.run(spec);
    CHECK_EQ(ordinary.items.size(), size_t(5));
    CHECK(!ordinary.items[0].find("provider_record")->has("ptt_origin"));
    CHECK(json::dump(ordinary.items[2]).find("2001:db8::4") == std::string::npos);

    h.clock += 3700;
    const auto first = h.run(spec, true);
    CHECK_EQ(first.items.size(), size_t(3));
    CHECK_EQ(first.items[0].integer("version"), 2);
    const auto& thread_evidence = first.items[0].find("provider_record")->find("ptt_origin")->as_array();
    CHECK_EQ(thread_evidence.size(), size_t(2));
    CHECK_EQ(thread_evidence[0].str("source_url"), url);
    CHECK_EQ(thread_evidence[0].str("account"), std::string("synth01"));
    CHECK_EQ(thread_evidence[0].str("post_id"), first.items[0].find("thread")->str("post_id"));
    const auto& post = first.items[2];
    const auto& own = post.find("provider_record")->find("ptt_origin")->as_array().front();
    CHECK_EQ(own.str("post_id"), post.find("thread")->str("post_id"));
    CHECK_EQ(own.str("published_at"), post.str("published_at"));
    CHECK_EQ(own.str("account"), std::string("pusherA"));
    CHECK(json::dump(*own.find("metadata")).find("2001:db8::4") != std::string::npos);
    CHECK_EQ(post.str("item_id"), ordinary.items[2].str("item_id"));
    for (auto item : first.items) {
        item.find("provider_record")->erase("ptt_origin");
        CHECK(json::dump(item).find("2001:db8::4") == std::string::npos);
        CHECK(json::dump(item).find("203.0.113.7") == std::string::npos);
    }

    h.clock += 22000;
    h.net.page(url, replace_all(article, "2001:db8::4", "2001:db8::5"));
    const auto correction = h.run(spec, true);
    CHECK_EQ(correction.items.size(), size_t(2));
    if (correction.items.size() != 2) return;
    CHECK_EQ(correction.items[1].str("item_id"), post.str("item_id"));
    CHECK_EQ(correction.items[1].integer("version"), 3);
}

TEST(ptt_authored_links_keep_their_post_and_refresh_on_href_changes) {
    Harness h;
    const std::string url = "https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html";
    h.net.page("https://forum.ptt.test/robots.txt", "", "text/plain", 404);
    h.net.page("https://forum.ptt.test/bbs/FixtureBoard/index.html", read_file(kFix + "/ptt_index.html"));
    auto article = replace_all(read_file(kFix + "/ptt_article.html"), "真的",
        R"(<a href="https://source.example.test/first">真的</a> https://plain.example.test/report <a href="https://source.example.test/?ip=2001%3Adb8%3A%3A4">metadata</a>)");
    article = replace_all(article, "引述", "<a href=\"https://source.example.test/opening\">引述</a>");
    h.net.page(url, article);
    const auto spec = load_spec_toml(read_file(kFix + "/ptt_v2.toml") + "\nretain_origin_evidence = true\n");
    const auto first = h.run(spec, true);
    CHECK_EQ(first.items.size(), size_t(5));
    if (first.items.size() != 5) return;
    const auto* opening_links = first.items[0].find("watch")->find("links");
    CHECK(opening_links && opening_links->as_array() == json::Array({"https://source.example.test/opening"}));
    const auto& push = first.items[2];
    auto links = push.find("watch")->find("links");
    CHECK(links && links->as_array() == json::Array({"https://source.example.test/first", "https://plain.example.test/report"}));
    CHECK(!first.items[3].find("watch")->has("links"));
    CHECK(first.items[0].find("provider_record")->has("ptt_origin"));

    h.clock += 3700;
    h.net.page(url, replace_all(article, "https://source.example.test/first", "https://source.example.test/corrected"));
    const auto changed = h.run(spec, true);
    CHECK_EQ(changed.items.size(), size_t(2));
    if (changed.items.size() != 2) return;
    CHECK_EQ(changed.items[0].integer("version"), 2);
    CHECK_EQ(changed.items[1].str("item_id"), push.str("item_id"));
    CHECK_EQ(changed.items[1].integer("version"), 2);
    CHECK_EQ(changed.items[1].str("text"), push.str("text"));
    CHECK_EQ(changed.items[1].find("watch")->find("links")->as_array().front().as_string(),
             std::string("https://source.example.test/corrected"));
}

TEST(records_resume_capped_documents_and_preserve_existing_identity) {
    Harness h;
    h.decisions.load_toml(R"TOML(
schema = "ghimera.decisions/1"
[[decision]]
id = "test.calendar"
sources = ["calendar"]
hosts = ["events.example.test"]
decision = "collect"
robots = "obey"
)TOML");
    auto spec = load_spec_toml(R"TOML(
schema = "ghimera.watch/1"
watch_id = "calendar"
title = "Calendar"
record_source = "calendar"
schedule = "0 * * * *"
[[sites]]
site_id = "events"
hosts = ["events.example.test"]
max_items_per_run = 1
revisit_after_seconds = [1]
item_kind = "election_calendar"
[[sites.seeds]]
url = "https://events.example.test/events"
kind = "records"
[sites.seeds.records]
path = "feeds[].days"
id = "{id}"
title = "{title}"
body = "{{details}} {detail}"
url = "https://events.example.test/{permalink}"
event_start = "start"
event_end = "end"
organiser = "Town Hall"
require = ["title"]
[sites.extraction]
language = "en"
timezone = "Asia/Taipei"
)TOML");
    const std::string url = "https://events.example.test/events";
    const std::string body = R"JSON({"feeds":[{"days":[
        {"id":"café /1","title":"Election","start":20261210,"end":"20261211143100","detail":{"b":2,"a":1},"permalink":"election"},
        {"id":2,"title":"Bad date","start":"invalid","detail":""},
        {"id":3,"title":" ","start":20261210,"detail":""}
    ]},{"days":[{"id":4,"title":"Results","start":"2026-12-12T00:00:00","detail":"","permalink":"results"}]}]})JSON";
    h.net.page("https://events.example.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(url, body, "application/json");
    h.net.pages[url].headers["etag"] = "\"event-1\"";
    const auto original_body = "2026-12-09 – 2026-12-11 14:31 Town Hall：Election\n\n{details} {\"a\": 1, \"b\": 2}";
    const auto identity = item_identity(spec, "events:café /1");
    h.state.save_item("calendar", "events:café /1", identity, url, "", "",
                      content_digest("Election", "", original_body), 4, h.clock, true, false);

    const auto first = h.run(spec);
    CHECK_EQ(first.items.size(), size_t(1));
    const auto& entry = first.items.front();
    check_item(entry);
    CHECK_EQ(entry.str("item_id"), identity);
    CHECK_EQ(entry.integer("version"), 5);
    CHECK_EQ(entry.str("url"), "https://events.example.test/election");
    CHECK_EQ(entry.str("published_at"), "");
    CHECK_EQ(entry.str("text"), "2026-12-10 – 2026-12-11 14:31 Town Hall：Election\n\n{details} {\"a\": 1, \"b\": 2}");
    CHECK_EQ(entry.find("event")->str("start"), "2026-12-10T00:00:00+08:00");
    CHECK_EQ(entry.find("event")->str("end"), "2026-12-11T14:31:00+08:00");
    CHECK_EQ(entry.find("watch")->str("extraction"), "records");
    CHECK_EQ(first.receipt.find("sites")->find("events")->integer("deferred"), 1);
    CHECK_EQ(first.receipt.find("sites")->find("events")->integer("records_skipped"), 1);
    CHECK_EQ(first.receipt.find("refusals")->as_array().front().str("reason"), "record_unreadable");
    CHECK_EQ(first.raw.size(), size_t(1));
    CHECK_EQ(h.net.calls.size(), size_t(2));  // robots and seed, with no requests for record URLs

    const auto second = h.run(spec);
    CHECK_EQ(second.items.size(), size_t(1));
    CHECK_EQ(second.items.front().str("text"), "2026-12-12 Town Hall：Results\n\n{details}");
    CHECK(h.net.requests.back().headers.empty());  // incomplete scan never stores an ETag

    h.net.page(url, "", "application/json", 304);
    const auto third = h.run(spec);
    CHECK(third.items.empty());
    CHECK_EQ(h.net.requests.back().headers.front().first, "If-None-Match");
    CHECK_EQ(h.net.count(url), 3);

    // A URL-only correction deferred behind another edit must still be revisited.
    auto edited = replace_all(body, R"("b":2)", R"("b":3)");
    edited = replace_all(edited, R"("permalink":"results")", R"("permalink":"corrected-results")");
    h.net.page(url, edited, "application/json");
    h.net.pages[url].headers["etag"] = "\"event-2\"";
    const auto first_edit = h.run(spec);
    CHECK_EQ(first_edit.items.size(), size_t(1));
    if (first_edit.items.size() != 1) return;
    CHECK_EQ(first_edit.items.front().str("item_id"), identity);
    CHECK_EQ(first_edit.receipt.find("sites")->find("events")->integer("deferred"), 1);
    const auto second_edit = h.run(spec);
    CHECK_EQ(second_edit.items.size(), size_t(1));
    if (second_edit.items.size() != 1) return;
    CHECK_EQ(second_edit.items.front().str("url"), "https://events.example.test/corrected-results");
    CHECK_EQ(second_edit.items.front().str("item_id"), second.items.front().str("item_id"));
    CHECK_EQ(second_edit.items.front().integer("version"), 2);
    CHECK(h.net.requests.back().headers.empty());
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.requests.back().headers.front().second, "\"event-2\"");
}

TEST(records_revisit_completed_bytes_after_a_partial_change_and_after_a_recipe_change) {
    Harness h;
    h.decisions.load_toml(R"toml(schema = "ghimera.decisions/1"
[[decision]]
id = "test.calendar"
sources = ["calendar"]
hosts = ["records.test"]
decision = "collect"
robots = "obey"
)toml");
    const std::string recipe = R"toml(schema = "ghimera.watch/1"
watch_id = "calendar"
title = "Snapshot"
record_source = "calendar"
schedule = "0 * * * *"
[[sites]]
site_id = "events"
hosts = ["records.test"]
max_items_per_run = 1
[[sites.seeds]]
url = "https://records.test/events"
kind = "records"
[sites.seeds.records]
id = "{id}"
title = "{title}"
event_start = "date"
)toml";
    const auto spec = load_spec_toml(recipe);
    const auto& url = spec.sites.front().seeds.front().url;
    const std::string baseline = R"([{"id":"one","title":"Original","date":"2026-12-10"}])";
    const std::string changed = R"([{"id":"one","title":"Temporary","date":"2026-12-10"},
                                    {"id":"two","title":"Pending","date":"2026-12-11"}])";
    h.net.page("https://records.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.revalidate.insert(url);
    auto serve = [&](const std::string& document, const std::string& etag) {
        h.net.page(url, document, "application/json");
        h.net.pages[url].headers["etag"] = etag;
    };
    serve(baseline, "\"baseline\"");
    const auto original = h.run(spec);
    CHECK_EQ(original.items.size(), size_t(1));
    if (original.items.size() != 1) return;
    const auto identity = original.items.front().str("item_id");

    serve(changed, "\"changed\"");
    const auto partial = h.run(spec);
    CHECK_EQ(partial.items.size(), size_t(1));
    if (partial.items.size() != 1) return;
    CHECK_EQ(partial.items.front().str("title"), "Temporary");
    CHECK_EQ(partial.receipt.find("sites")->find("events")->integer("deferred"), 1);
    const auto checkpoint = h.state.page("records calendar events " + url);
    CHECK(!checkpoint || (checkpoint->etag.empty() && checkpoint->body_sha256.empty()));

    serve(baseline, "\"baseline\"");
    const auto restored = h.run(spec);
    CHECK(h.net.requests.back().headers.empty());
    CHECK_EQ(restored.items.size(), size_t(1));
    if (restored.items.size() != 1) return;
    CHECK_EQ(restored.items.front().str("item_id"), identity);
    CHECK_EQ(restored.items.front().str("title"), "Original");
    CHECK_EQ(restored.items.front().integer("version"), 3);

    const auto cached = h.run(spec);
    CHECK(cached.items.empty());
    CHECK_EQ(cached.receipt.find("sites")->find("events")->integer("list_not_modified"), 1);

    const auto corrected = load_spec_toml(replace_all(recipe, "title = \"{title}\"", "title = \"Calendar: {title}\""));
    const auto reprojected = h.run(corrected);
    CHECK(h.net.requests.back().headers.empty());
    CHECK_EQ(reprojected.items.size(), size_t(1));
    if (reprojected.items.size() != 1) return;
    CHECK_EQ(reprojected.items.front().str("item_id"), identity);
    CHECK_EQ(reprojected.items.front().str("title"), "Calendar: Original");
    CHECK_EQ(reprojected.items.front().integer("version"), 4);
    const auto reverted = h.run(spec);
    CHECK_EQ(reverted.items.size(), size_t(1));
    if (reverted.items.size() != 1) return;
    CHECK_EQ(reverted.items.front().str("title"), "Original");
    CHECK_EQ(reverted.items.front().integer("version"), 5);
}

TEST(records_revalidate_only_a_checkpoint_from_the_requested_response) {
    Harness h;
    h.decisions.load_toml(R"toml(schema = "ghimera.decisions/1"
[[decision]]
id = "test.calendar"
sources = ["calendar"]
hosts = ["records.test"]
decision = "collect"
robots = "obey"
)toml");
    const auto spec = load_spec_toml(R"toml(schema = "ghimera.watch/1"
watch_id = "calendar"
title = "Snapshot"
record_source = "calendar"
schedule = "0 * * * *"
[[sites]]
site_id = "events"
hosts = ["records.test"]
[[sites.seeds]]
url = "https://records.test/events"
kind = "records"
[sites.seeds.records]
id = "{id}"
title = "{title}"
event_start = "date"
)toml");
    const auto& url = spec.sites.front().seeds.front().url;
    const auto page_key = "records calendar events " + url;
    const std::string body = R"([{"id":"one","title":"Original","date":"2026-12-10"}])";
    h.state.save_page(page_key, "\"legacy\"", "", sha256_hex(body), h.clock);
    h.net.page("https://records.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(url, "", "application/json", 304);
    auto unsolicited = h.run(spec);
    CHECK(h.net.requests.back().headers.empty());
    const auto& refusals = unsolicited.receipt.find("refusals")->as_array();
    CHECK(!refusals.empty());
    if (!refusals.empty()) CHECK_EQ(refusals.front().str("reason"), "list_unavailable");

    h.net.page(url, body, "application/json");
    h.net.pages[url].headers["etag"] = "\"redirected\"";
    h.net.pages[url].final_url = "https://records.test/mirror";
    h.net.pages[url].hops = {url};
    CHECK_EQ(h.run(spec).items.size(), size_t(1));
    h.net.revalidate.insert(url);
    CHECK(h.run(spec).items.empty());
    CHECK(h.net.requests.back().headers.empty());

    h.net.page(url, body, "application/json");
    h.net.pages[url].headers["etag"] = "\"direct\"";
    CHECK(h.run(spec).items.empty());
    CHECK(h.net.requests.back().headers.empty());
    const auto direct = h.run(spec);
    CHECK(!h.net.requests.back().headers.empty());
    if (h.net.requests.back().headers.empty()) return;
    CHECK_EQ(h.net.requests.back().headers.front().second, "\"direct\"");
    CHECK_EQ(direct.receipt.find("sites")->find("events")->integer("list_not_modified"), 1);
}

TEST(structured_feeds_version_exact_event_times_and_preserve_deferred_edits) {
    for (const std::string kind : {"records", "api"}) {
        Harness h;
        const auto robots = kind == "api" ? "api_terms" : "obey";
        h.decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"test.events\"\n"
                              "sources = [\"calendar\"]\nhosts = [\"events.test\"]\ndecision = \"collect\"\nrobots = \"" +
                              std::string(robots) + "\"\n");
        const auto spec = load_spec_toml(R"toml(schema = "ghimera.watch/2"
watch_id = "events"
title = "Calendar"
record_source = "calendar"
schedule = "0 * * * *"
[[sites]]
site_id = "official"
hosts = ["events.test"]
terms_decision = "test.events"
max_items_per_run = 1
[[sites.seeds]]
url = "https://events.test/schedule"
)toml" + std::string("kind = \"") + kind + "\"\n" + (kind == "api" ? "[sites.seeds.api]\n" : "") + R"toml(
[sites.seeds.records]
id = "{id}"
title = "{title}"
event_start = "start"
event_end = "end"
)toml");
        const auto& url = spec.sites.front().seeds.front().url;
        const std::string baseline = R"([
            {"id":"one","title":"Town hall","start":"2026-12-15T14:30:01+08:00","end":"2026-12-15T15:00:02+08:00"},
            {"id":"two","title":"Briefing","start":"2026-12-15T16:00:00+08:00","end":"2026-12-15T16:30:10+08:00"}
        ])";
        h.net.page("https://events.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
        h.net.page(url, baseline, "application/json");
        const auto first = h.run(spec);
        const auto second = h.run(spec);
        CHECK_EQ(first.items.size(), size_t(1));
        CHECK_EQ(second.items.size(), size_t(1));
        if (first.items.size() != 1 || second.items.size() != 1) continue;
        const auto& town_hall = first.items.front();
        const auto& briefing = second.items.front();
        CHECK_EQ(town_hall.str("title"), "Town hall");
        CHECK_EQ(briefing.str("title"), "Briefing");

        auto corrected = replace_all(baseline, "14:30:01+08:00", "14:30:01+09:00");
        corrected = replace_all(corrected, "16:30:10+08:00", "16:30:40+08:00");
        h.net.page(url, corrected, "application/json");
        const auto corrected_town_hall = h.run(spec);
        const auto corrected_briefing = h.run(spec);
        CHECK_EQ(corrected_town_hall.items.size(), size_t(1));
        CHECK_EQ(corrected_briefing.items.size(), size_t(1));
        if (corrected_town_hall.items.size() != 1 || corrected_briefing.items.size() != 1) continue;
        const auto& hall = corrected_town_hall.items.front();
        const auto& brief = corrected_briefing.items.front();
        CHECK_EQ(hall.str("text"), town_hall.str("text"));
        CHECK_EQ(brief.str("text"), briefing.str("text"));
        CHECK_EQ(hall.str("item_id"), town_hall.str("item_id"));
        CHECK_EQ(brief.str("item_id"), briefing.str("item_id"));
        CHECK_EQ(hall.find("event")->str("start"), "2026-12-15T14:30:01+09:00");
        CHECK_EQ(brief.find("event")->str("end"), "2026-12-15T16:30:40+08:00");
        CHECK_EQ(hall.integer("version"), 2);
        CHECK_EQ(brief.integer("version"), 2);
        CHECK(h.run(spec).items.empty());
    }
}

TEST(records_parse_a_bom_and_quoted_multiline_csv_fields) {
    RecordsMapping mapping;
    mapping.format = "csv";
    mapping.id = "{id}";
    mapping.title = "{title}";
    mapping.body = "{body}";
    mapping.published = "published";
    mapping.require = {"published"};
    auto rows = ghn::records_of("\xEF\xBB\xBF"
        "id,title,published,body\r\n"
        "a,\"Notice, amended\",20261210131500,\"One\r\nTwo \"\"quoted\"\"\"\r\n"
        "b,Missing,,\r\n", mapping);
    CHECK_EQ(rows.size(), size_t(2));
    CHECK(record_missing(rows[1], mapping));
    auto event = read_record(rows[0], mapping, "UTC", "https://events.example.test/feed.csv");
    CHECK_EQ(event.url, "https://events.example.test/feed.csv#a");
    CHECK_EQ(event.published->raw, "20261210131500");
    CHECK_EQ(event.published->iso, "2026-12-10T13:15:00+00:00");
    CHECK_EQ(event.body, "2026-12-10 13:15 Notice, amended\n\nOne\r\nTwo \"quoted\"");
    CHECK(!event.start);
}

TEST(index_windows_include_named_archives_before_older_days) {
    Seed seed;
    seed.index_pointer_pattern = "\\.index\\.zip$";
    seed.index_window_minutes = 15;
    seed.index_backfill_windows = 2;
    const auto windows = index_files("12 34 https://catalog.example.test/20270101000000.index.zip\n"
                                     "12 34 https://catalog.example.test/20270101000000.skip.zip\n", seed);
    CHECK_EQ(windows.size(), size_t(3));
    CHECK(windows[0].named);
    CHECK(!windows[1].named);
    CHECK_EQ(windows[1].url, "https://catalog.example.test/20261231234500.index.zip");
    CHECK_EQ(windows[2].url, "https://catalog.example.test/20261231233000.index.zip");
}

TEST(index_frontier_survives_a_moving_pointer_and_capped_acquisition) {
    Harness h;
    h.decisions.load_toml(R"TOML(
schema = "ghimera.decisions/1"
[[decision]]
id = "test.index"
sources = ["outlet_fetch"]
hosts = ["catalog.example.test", "press.example.test"]
decision = "collect"
robots = "obey"
)TOML");
    auto spec = load_spec_toml(R"TOML(
schema = "ghimera.watch/1"
watch_id = "index-case"
title = "Indexed outlets"
record_source = "outlet_fetch"
schedule = "*/10 * * * *"
[[sites]]
site_id = "outlets"
hosts = ["catalog.example.test", "press.example.test"]
follow = ['^https://press\.example\.test/']
stop = ['/ignore', '\.idx$']
max_items_per_run = 1
[[sites.seeds]]
kind = "index"
url = "https://catalog.example.test/latest"
index_pointer_pattern = '\.idx$'
index_url_column = 2
index_window_minutes = 15
index_backfill_windows = 1
index_files_per_run = 2
)TOML");
    std::string pointer = "https://catalog.example.test/latest";
    std::string first_file = "http://catalog.example.test/20270101000000.idx";
    std::string upgraded_file = "https://catalog.example.test:443/20270101000000.idx";
    std::string newest = "http://catalog.example.test/20270101001500.idx";
    std::string older = "http://catalog.example.test/20261231234500.idx";
    h.net.page("https://catalog.example.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page("http://catalog.example.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page("https://press.example.test/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(pointer, "hash " + first_file + " https://other.example.test/forbidden.idx", "text/plain");
    h.net.pages[pointer].headers["etag"] = "\"index-1\"";
    const std::string index_body = "a\tb\thttps://press.example.test/a\r\n"
                                   "a\tb\thttps://press.example.test/b\r\n"
                                   "a\tb\thttps://press.example.test/ignore\r\n";
    h.net.page(first_file, "", "text/plain", 301);
    h.net.pages[first_file].headers["location"] = upgraded_file;
    h.net.page(upgraded_file, index_body, "text/plain");
    h.net.page(newest, "a\tb\thttps://press.example.test/c", "text/plain");
    for (const auto* name : {"a", "b", "c"})
        h.net.page(std::string("https://press.example.test/") + name, "<html><title>Article</title><p>Text.</p></html>");

    auto first = h.run(spec);
    CHECK_EQ(first.items.size(), size_t(1));
    CHECK_EQ(first.items.front().str("url"), "https://press.example.test/a");
    CHECK_EQ(first.receipt.find("sites")->find("outlets")->integer("index_links_pending"), 1);
    auto origin = first.items.front().find("provider_record")->find("index_discovery");
    CHECK(origin != nullptr);
    CHECK_EQ(origin->str("pointer_url"), pointer);
    CHECK_EQ(origin->str("file_url"), first_file);
    CHECK_EQ(origin->str("file_sha256"), sha256_hex(index_body));
    CHECK_EQ(h.net.count("https://other.example.test/forbidden.idx"), 0);

    h.net.page(pointer, newest, "text/plain");
    h.net.pages[pointer].headers["etag"] = "\"index-2\"";
    auto& pending = h.net.pages.at("https://press.example.test/b");
    pending.truncated = true;
    auto incomplete = h.run(spec);
    CHECK(incomplete.items.empty());
    CHECK_EQ(incomplete.receipt.find("sites")->find("outlets")->integer("index_links_pending"), 1);
    CHECK_EQ(h.net.count(newest), 0);
    pending.truncated = false;
    auto second = h.run(spec);
    CHECK_EQ(second.items.size(), size_t(1));
    CHECK_EQ(second.items.front().str("url"), "https://press.example.test/b");
    CHECK_EQ(h.net.count(newest), 1);
    CHECK_EQ(h.net.count(first_file), 1);
    CHECK_EQ(h.net.count(upgraded_file), 1);

    h.net.page(pointer, "", "text/plain", 304);
    auto third = h.run(spec);
    CHECK_EQ(third.items.size(), size_t(1));
    CHECK_EQ(third.items.front().str("url"), "https://press.example.test/c");
    CHECK_EQ(h.net.count(newest), 1);
    CHECK_EQ(h.net.count(older), 0);
    const std::string different_file = "https://catalog.example.test/other.idx";
    h.net.page(older, "", "text/plain", 301);
    h.net.pages[older].headers["location"] = different_file;
    auto fourth = h.run(spec);
    CHECK(fourth.items.empty());
    CHECK_EQ(h.net.count(older), 1);
    CHECK_EQ(h.net.count(different_file), 0);
    CHECK_EQ(fourth.receipt.find("refusals")->as_array().front().str("reason"), "redirect_out_of_scope");
    h.net.page(older, "", "text/plain", 404);
    auto missing = h.run(spec);
    CHECK(missing.items.empty());
    CHECK_EQ(missing.receipt.find("sites")->find("outlets")->integer("index_files_absent"), 1);
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(older), 2);
}

TEST(index_retries_leave_room_for_a_new_archive_without_overriding_a_host_hold) {
    Harness h;
    h.decisions.load_toml(R"TOML(schema = "ghimera.decisions/1"
[[decision]]
id = "test.index"
sources = ["outlet_fetch"]
hosts = ["catalog.example.test", "held.example.test", "press.example.test"]
decision = "collect"
robots = "obey"
)TOML");
    const auto spec = load_spec_toml(R"TOML(schema = "ghimera.watch/1"
watch_id = "index-retry"
title = "Indexed outlets"
record_source = "outlet_fetch"
schedule = "*/10 * * * *"
[[sites]]
site_id = "outlets"
hosts = ["catalog.example.test", "held.example.test", "press.example.test"]
follow = ['/story/']
max_items_per_run = 1
[[sites.seeds]]
kind = "index"
url = "https://catalog.example.test/latest"
index_pointer_pattern = '\.idx$'
index_url_column = 0
index_files_per_run = 1
)TOML");
    const std::string pointer = "https://catalog.example.test/latest";
    const std::string old_file = "https://catalog.example.test/old.idx";
    const std::string next_file = "https://catalog.example.test/new.idx";
    const std::string held = "https://held.example.test/story/held";
    const std::string ready = "https://press.example.test/story/next";
    for (const auto* host : {"catalog.example.test", "held.example.test", "press.example.test"})
        h.net.page(std::string("https://") + host + "/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
    h.net.page(pointer, old_file, "text/plain");
    h.net.page(old_file, held, "text/plain");
    h.net.page(held, "<html><title>Unavailable</title></html>", "text/html", 403);
    CHECK(h.run(spec).items.empty());
    CHECK(h.pacer.available("held.example.test").size() > 0);

    h.net.page(pointer, next_file, "text/plain");
    h.net.page(next_file, ready, "text/plain");
    h.net.page(ready, "<title>Next story</title><p>Still collecting.</p>");
    const auto queued = h.run(spec);
    CHECK_EQ(h.net.count(next_file), 1);
    CHECK_EQ(queued.receipt.find("sites")->find("outlets")->integer("index_links_pending"), 2);
    const auto progressed = h.run(spec);
    CHECK_EQ(progressed.items.size(), size_t(1));
    CHECK_EQ(progressed.items.front().str("url"), ready);
    CHECK_EQ(h.net.count(held), 1);
    CHECK_EQ(progressed.receipt.find("sites")->find("outlets")->integer("index_links_pending"), 1);

    h.clock = h.state.host("held.example.test").cooldown_until + 1;
    h.net.page(held, "<title>Recovered story</title><p>Original article.</p>");
    const auto returned = h.run(spec);
    CHECK_EQ(returned.items.size(), size_t(1));
    CHECK_EQ(returned.items.front().str("url"), held);
    const auto& discovery = *returned.items.front().find("provider_record")->find("index_discovery");
    CHECK_EQ(discovery.str("file_url"), old_file);
    CHECK_EQ(discovery.str("file_sha256"), sha256_hex(held));
    CHECK_EQ(h.net.count(old_file), 1);
    CHECK(h.run(spec).items.empty());
}

TEST(mixed_index_and_listing_share_page_and_item_budgets) {
    for (const int page_cap : {1, 2}) {
        Harness h;
        h.decisions.load_toml(R"TOML(schema = "ghimera.decisions/1"
[[decision]]
id = "test.index"
sources = ["outlet_fetch"]
hosts = ["press.example.test"]
decision = "collect"
robots = "obey"
)TOML");
        const std::string host = "https://press.example.test";
        const std::string head = host + "/listing", pointer = host + "/latest", file = host + "/archive.idx";
        const std::string checked = "watch discovery mixed-index outlets " + head;
        const std::string current = host + "/story/first", archived = host + "/story/old",
                          next = host + "/story/second";
        auto spec = load_spec_toml(R"TOML(schema = "ghimera.watch/1"
watch_id = "mixed-index"
title = "Mixed outlet formats"
record_source = "outlet_fetch"
schedule = "*/10 * * * *"
[[sites]]
site_id = "outlets"
hosts = ["press.example.test"]
follow = ['/story/']
max_items_per_run = 1
[[sites.seeds]]
kind = "list"
url = "https://press.example.test/listing"
[[sites.seeds]]
kind = "index"
url = "https://press.example.test/latest"
index_pointer_pattern = '\.idx$'
index_url_column = 0
index_files_per_run = 1
)TOML");
        spec.sites.front().max_pages_per_run = page_cap;
        h.net.page(host + "/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
        h.net.page(pointer, file, "text/plain");
        h.net.page(file, archived, "text/plain");
        for (const auto& url : {current, archived, next})
            h.net.page(url, "<title>Story</title><p>A synthetic story found by the collector.</p>");
        h.net.page(head, "<a href='/story/first'>First</a>");
        h.net.pages[head].headers["etag"] = "\"first\"";
        CHECK_EQ(h.run(spec).items.at(0).str("url"), current);
        CHECK_EQ(h.net.count(pointer), page_cap - 1);
        CHECK_EQ(h.state.page(checked)->etag, "\"first\"");

        h.net.page(head, "<a href='/story/second'>Second</a>");
        h.net.pages[head].headers["etag"] = "\"second\"";
        const auto archive = h.run(spec);
        CHECK_EQ(archive.items.size(), size_t(1));
        CHECK_EQ(archive.items.front().str("url"), archived);
        CHECK(archive.items.front().find("provider_record")->find("index_discovery"));
        if (page_cap == 2) {
            CHECK_EQ(h.state.page(checked)->etag, "\"second\"");
            auto waiting = h.state.pending_watch_leads(spec.watch_id, spec.sites.front().site_id, 1);
            CHECK_EQ(std::get<0>(waiting.at(0)), next);
            CHECK_EQ(std::get<1>(waiting.at(0)), "Second");
            // The article is still reachable after it falls off the listing.
            h.net.page(head, "<p>No current articles</p>");
            h.net.pages[head].headers["etag"] = "\"empty\"";
        } else {
            CHECK_EQ(h.state.page(checked)->etag, "\"first\"");
        }
        CHECK_EQ(h.run(spec).items.at(0).str("url"), next);
        CHECK_EQ(h.state.page(checked)->etag, page_cap == 2 ? "\"empty\"" : "\"second\"");
        CHECK_EQ(h.net.count(file), 1);
    }
}

TEST(index_rejects_invalid_zip_instead_of_publishing_partial_rows) {
    Seed seed;
    try {
        index_links("PK\x03\x04" "broken archive", seed, 1024);
        CHECK(false);
    } catch (const std::runtime_error&) {}
}

TEST(index_streams_fields_that_cross_zip_chunks_and_members) {
    const auto path = temp_dir() + "/rows.zip";
    const auto archive = zipOpen64(path.c_str(), APPEND_STATUS_CREATE);
    CHECK(archive);
    if (!archive) return;
    const std::string first = "https://catalog.example.test/article/first";
    const std::string second = "http://catalog.example.test/article/second";
    const std::string third = "https://catalog.example.test/article/third";
    const std::string ignored = "https://other.example.test/article/skipped";
    const std::string a = std::string(65535, 'x') + "||" + first + "||" +
        std::string(65536, 'x') + "\r\n0||" + ignored + "\n0||" + second;
    const std::string b = std::string(65532, 'x') + "||" + third + "\n0||" + std::string(65536, 'x');
    auto member = [&](const char* name, const std::string& body) {
        CHECK_EQ(zipOpenNewFileInZip(archive, name, nullptr, nullptr, 0, nullptr, 0, nullptr, 0, 0), ZIP_OK);
        CHECK_EQ(zipWriteInFileInZip(archive, body.data(), static_cast<unsigned>(body.size())), ZIP_OK);
        CHECK_EQ(zipCloseFileInZip(archive), ZIP_OK);
    };
    member("first.tsv", a);
    member("second.tsv", b);
    CHECK_EQ(zipClose(archive, nullptr), ZIP_OK);
    auto compressed = read_file(path);
    Seed seed;
    seed.index_delimiter = "||";
    seed.index_url_column = 1;
    const auto accepted = [&](const std::string& url) { return url != ignored; };
    const auto expanded = a.size() + b.size();
    const std::vector<std::string> expected{first, second, third};
    CHECK(index_links(compressed, seed, expanded, accepted) == expected);
    CHECK(index_links(a + "\n" + b, seed, expanded + 1, accepted) == expected);
    for (const auto& body : {compressed, a + "\n" + b}) {
        int checked = 0;
        const auto accept_until_cancel = [&](const std::string&) { ++checked; return true; };
        const auto cancelled = [&] { return checked != 0; };
        CHECK(!index_links(body, seed, expanded + 1, accept_until_cancel, cancelled));
        CHECK_EQ(checked, 1);
    }
    CHECK_THROWS(index_links(compressed, seed, expanded - 1, accepted));
    const auto corrupt_at = compressed.find(third);
    CHECK(corrupt_at != std::string::npos);
    compressed.at(corrupt_at + third.size() - 1) = 'X';
    CHECK_THROWS(index_links(compressed, seed, expanded, accepted));
}

TEST(cancelled_archive_checkpoint_leaves_the_whole_file_pending) {
    Harness h;
    const std::string watch = "watch", site = "site", host = "https://catalog.example.test";
    const std::string pointer = host + "/pointer", file = host + "/archive.zip";
    const std::vector<std::string> urls{host + "/first", host + "/second", host + "/third"};
    const auto digest = sha256_hex("archive");
    h.state.queue_index_files(watch, site, pointer, {{file, true}});
    h.state.attempt_index_file(watch, site, file, h.clock);

    int checks = 0;
    const auto cancelled = [&] { return ++checks == 3; };
    CHECK(!h.state.finish_index_file(watch, site, pointer, file, digest, urls, h.clock, cancelled));
    CHECK_EQ(h.state.pending_index_count(watch, site, 10), 0);
    const auto waiting = h.state.pending_index_files(watch, site, pointer, 1);
    CHECK_EQ(waiting.at(0).url, file);
    CHECK_EQ(waiting.at(0).attempted_at, h.clock);

    CHECK(h.state.finish_index_file(watch, site, pointer, file, digest, urls, h.clock));
    CHECK(h.state.pending_index_files(watch, site, pointer, 1).empty());
    const auto delivered = h.state.pending_index_links(watch, site, 10);
    CHECK_EQ(delivered.size(), urls.size());
    for (size_t i = 0; i < delivered.size(); ++i) {
        CHECK_EQ(delivered[i].url, urls.at(i));
        CHECK_EQ(delivered[i].file_sha256, digest);
    }
}

TEST(naver_discovery_revalidates_only_the_direct_rss_or_section_response) {
    for (const std::string kind : {"blog", "news"}) {
        Harness h;
        h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.naver"
sources = ["naver"]
hosts = ["content.example.test"]
decision = "collect"
robots = "obey"
)");
        const bool blog = kind == "blog";
        const std::string base = "https://content.example.test";
        const std::string seed = base + (blog ? "/feeds/writer" : "/section");
        const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "discovery-check"
title = "Discovery fixture"
record_source = "naver"
schedule = "0 0 * * *"
[[sites]]
site_id = "discovery"
hosts = ["content.example.test"]
[[sites.seeds]]
)" + std::string(blog ? "kind = \"naver_rss\"\n" : "kind = \"naver_section\"\n") +
            "url = \"" + seed + "\"\n[sites.naver]\nkind = \"" + kind + "\"\n" +
            R"(lead_pattern = 'https://content[.]example[.]test/read/(?<owner>[a-z]+)/(?<post>[0-9]+)'
public_url = "https://content.example.test/read/{owner}/{post}"
article_url = "https://content.example.test/read/{owner}/{post}"
author_scope = "example"
)" + (blog ? R"(rss_url = "https://content.example.test/feeds/{owner}"
rss_owners = ["writer"]
rss_refresh_seconds = 60
)" : ""));
        const auto page_key = "naver:discovery-check:" + kind + " " + seed;
        const auto mirror = base + "/mirror";
        const std::string mime = blog ? "application/rss+xml" : "text/html";
        const std::string etag = "\"shared\"";
        const std::string modified = "Wed, 09 Dec 2026 08:00:00 GMT";
        const auto story_url = [&](const std::string& post) { return base + "/read/writer/" + post; };
        const auto discovery = [&](const std::string& post) {
            return blog ? "<rss version='2.0'><channel><item><title>Story</title><link>" + story_url(post) +
                "</link></item></channel></rss>" : "<a href='" + story_url(post) + "'>Story</a>";
        };
        const auto poll = [&] {
            h.clock += 61;
            return h.run(spec);
        };
        const auto request_headers = [&](const std::string& url) {
            const auto at = std::find_if(h.net.requests.rbegin(), h.net.requests.rend(),
                                         [&](const auto& request) { return request.url == url; });
            CHECK(at != h.net.requests.rend());
            return at == h.net.requests.rend() ? decltype(FetchRequest::headers){} : at->headers;
        };
        const auto expect_unmatched_304 = [&](const RunResult& run) {
            const auto& refusals = run.receipt.find("refusals")->as_array();
            CHECK_EQ(refusals.size(), size_t(1));
            if (!refusals.empty()) CHECK_EQ(refusals.front().str("reason"), "naver_discovery_unavailable");
        };

        h.net.page(base + "/robots.txt", "User-agent: *\nAllow: /\n", "text/plain");
        h.state.save_page(page_key, etag, modified, sha256_hex(discovery("101")), h.clock);
        h.net.page(seed, "", mime, 304);
        expect_unmatched_304(poll());
        CHECK(request_headers(seed).empty());

        h.net.page(seed, "", mime, 302);
        h.net.pages[seed].headers["location"] = mirror;
        h.net.page(mirror, discovery("101"), mime);
        h.net.pages[mirror].headers["etag"] = etag;
        h.net.pages[mirror].headers["last-modified"] = modified;
        const std::string article = R"(<div class="se-main-container" id="dic_area">Text
<a href="https://citation.example.test/post">source</a></div>)";
        h.net.page(story_url("101"), article);
        h.net.page(story_url("102"), article);
        const auto mirrored = poll();
        CHECK_EQ(mirrored.items.size(), size_t(1));
        CHECK(request_headers(seed).empty());
        CHECK(request_headers(mirror).empty());

        h.net.page(seed, discovery("102"), mime);
        h.net.pages[seed].headers["etag"] = etag;
        h.net.pages[seed].headers["last-modified"] = modified;
        h.net.revalidate.insert(seed);
        const auto direct = poll();
        CHECK_EQ(direct.items.size(), size_t(1));
        if (!direct.items.empty()) CHECK_EQ(direct.items.front().str("item_id"), kind + "/writer/102");
        CHECK(request_headers(seed).empty());

        const decltype(FetchRequest::headers) expected{
            {"If-None-Match", etag}, {"If-Modified-Since", modified}};
        const auto unchanged = poll();
        CHECK(unchanged.items.empty());
        CHECK(unchanged.receipt.find("refusals")->as_array().empty());
        CHECK_EQ(unchanged.receipt.find("sites")->find("discovery")->integer("naver_discovery_not_modified"), 1);
        CHECK(request_headers(seed) == expected);
        h.net.page(seed, "", mime, 302);
        h.net.pages[seed].headers["location"] = mirror;
        h.net.page(mirror, "", mime, 304);
        expect_unmatched_304(poll());
        CHECK(request_headers(mirror).empty());
        if (blog) {
            const auto requests = h.net.count(seed);
            h.run(spec);
            CHECK_EQ(h.net.count(seed), requests);
        }
    }
}

TEST(youtube_atom_resumes_before_using_feed_validators) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.youtube"
sources = ["youtube"]
hosts = ["video.example.test"]
decision = "collect"
robots = "obey"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "video-test"
title = "Atom fixture"
record_source = "youtube"
schedule = "0 0 * * *"
[[sites]]
site_id = "channel"
hosts = ["video.example.test"]
max_items_per_run = 1
[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/channel-feed"
[sites.seeds.youtube_atom]
channel_id = "chan-1"
canonical_origin = "https://video.example.test"
)");
    const std::string feed = "https://video.example.test/channel-feed";
    const std::string body = R"(<feed xmlns="http://www.w3.org/2005/Atom" xmlns:y="http://www.youtube.com/xml/schemas/2015">
<entry><y:videoId>video-1</y:videoId><title>One</title></entry>
<entry><y:videoId>video-2</y:videoId><title>Two</title></entry></feed>)";
    h.net.page(feed, body, "application/atom+xml");
    h.net.pages[feed].headers["etag"] = "\"channel-1\"";
    auto first = h.run(spec);
    CHECK_EQ(first.items.size(), size_t(1));
    CHECK_EQ(first.items.front().str("item_id"), "video-1");
    auto second = h.run(spec);
    CHECK_EQ(second.items.size(), size_t(1));
    CHECK_EQ(second.items.front().str("item_id"), "video-2");
    CHECK_EQ(h.net.count(feed), 1);
    h.net.page(feed, "", "application/atom+xml", 304);
    CHECK(h.run(spec).items.empty());
    CHECK_EQ(h.net.count(feed), 2);
    const auto& conditional = h.net.requests.back().headers;
    CHECK_EQ(conditional.size(), size_t(1));
    CHECK_EQ(conditional.front().first, "If-None-Match");
    CHECK_EQ(conditional.front().second, "\"channel-1\"");
}

TEST(youtube_atom_revalidates_only_after_a_complete_direct_response) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.youtube"
sources = ["youtube"]
hosts = ["video.example.test"]
decision = "collect"
robots = "obey"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "feed-validator"
title = "Atom fixture"
record_source = "youtube"
schedule = "0 0 * * *"
[[sites]]
site_id = "channel"
hosts = ["video.example.test"]
max_items_per_run = 1
[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/channel-feed"
[sites.seeds.youtube_atom]
channel_id = "chan-1"
canonical_origin = "https://video.example.test"
)");
    const auto& site = spec.sites.front();
    const auto& feed = site.seeds.front().url;
    const auto key = sha256_hex(spec.watch_id + "\n" + spec.digest + "\n" + site.site_id + "\n" + feed);
    const auto page_key = "youtube_atom " + key;
    const std::string etag = "\"shared-tag\"";
    const std::string modified = "Wed, 09 Dec 2026 08:00:00 GMT";
    const std::string type = "application/atom+xml";
    const std::string mirror = "https://video.example.test/mirror";
    const std::string entries = R"(<feed xmlns="http://www.w3.org/2005/Atom" xmlns:y="http://www.youtube.com/xml/schemas/2015">
<entry><y:videoId>video-1</y:videoId><title>One</title></entry>
<entry><y:videoId>video-2</y:videoId><title>Two</title></entry></feed>)";
    const std::string replacement = R"(<feed xmlns="http://www.w3.org/2005/Atom" xmlns:y="http://www.youtube.com/xml/schemas/2015">
<entry><y:videoId>video-3</y:videoId><title>Three</title></entry></feed>)";
    auto set_validators = [&] {
        h.net.pages[feed].headers["etag"] = etag;
        h.net.pages[feed].headers["last-modified"] = modified;
    };
    auto expect_unmatched_304 = [&](const RunResult& r) {
        const auto& refusals = r.receipt.find("refusals")->as_array();
        CHECK_EQ(refusals.size(), size_t(1));
        if (!refusals.empty()) CHECK_EQ(refusals.front().str("reason"), "list_unavailable");
    };

    h.state.save_page(page_key, etag, modified, sha256_hex(entries), h.clock);
    h.net.page(feed, "", type, 304);
    expect_unmatched_304(h.run(spec));
    CHECK(h.net.requests.back().headers.empty());

    h.net.page(feed, entries, type);
    h.net.pages[feed].final_url = mirror;
    h.net.pages[feed].hops = {feed};
    set_validators();
    const auto first = h.run(spec);
    CHECK_EQ(first.items.size(), size_t(1));
    if (!first.items.empty()) CHECK_EQ(first.items.front().str("item_id"), "video-1");
    CHECK(h.net.requests.back().headers.empty());
    const auto pending = h.state.control_get("youtube_atom_pending", key);
    if (!pending) { CHECK(pending.has_value()); return; }
    auto legacy = json::parse(*pending);
    legacy.set("etag", etag);
    legacy.set("last-modified", modified);
    h.state.control_set("youtube_atom_pending", key, json::dump(legacy));

    h.net.page(feed, replacement, type);
    set_validators();
    h.net.revalidate.insert(feed);
    const auto continued = h.run(spec);
    CHECK_EQ(continued.items.size(), size_t(1));
    if (!continued.items.empty()) CHECK_EQ(continued.items.front().str("item_id"), "video-2");
    CHECK_EQ(h.net.count(feed), 2);
    const auto fresh = h.run(spec);
    CHECK_EQ(fresh.items.size(), size_t(1));
    if (!fresh.items.empty()) CHECK_EQ(fresh.items.front().str("item_id"), "video-3");
    CHECK(h.net.requests.back().headers.empty());

    CHECK(h.run(spec).items.empty());
    const std::vector<std::pair<std::string, std::string>> expected{
        {"If-None-Match", etag}, {"If-Modified-Since", modified}};
    CHECK(h.net.requests.back().headers == expected);
    h.net.page(feed, "", type, 304);
    h.net.pages[feed].final_url = mirror;
    h.net.pages[feed].hops = {feed};
    expect_unmatched_304(h.run(spec));
}

TEST(youtube_comment_schedule_keeps_future_offsets_and_bounds_known_video_backfill) {
    VideoCommentsRecipe plan;
    plan.offsets_seconds = {3600, 21600, 86400};
    plan.backfill_seconds = 172800;
    EventRecord video;
    video.published = parse_date("2026-12-01T12:00:00Z");
    const double published = video.published->epoch;
    auto due = [&](double now, bool known, bool mission) {
        auto schedule = video_comment_schedule(plan, video, now, known, mission);
        return schedule.is_null() ? json::Array{} : schedule.find("times")->as_array();
    };
    CHECK(due(published, false, false) == json::Array({published + 3600, published + 21600, published + 86400}));
    CHECK(due(published + 7200, true, false) == json::Array({published + 7200, published + 21600, published + 86400}));
    CHECK(due(published + 172801, true, false).empty());
    CHECK(due(published, false, true) == json::Array({json::Value(published)}));
}

TEST(youtube_import_resumes_incumbent_versions_and_spent_quota) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.youtube-atom"
sources = ["youtube"]
hosts = ["video.example.test"]
decision = "collect"
robots = "obey"
[[decision]]
id = "test.youtube-api"
sources = ["youtube"]
hosts = ["api.example.test"]
decision = "collect"
robots = "api_terms"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "cutover"
title = "YouTube import"
record_source = "youtube"
schedule = "0 0 * * *"
[[sites]]
site_id = "channel"
hosts = ["video.example.test", "api.example.test"]
[[sites.seeds]]
kind = "youtube_atom"
url = "https://video.example.test/feed"
[sites.seeds.youtube_atom]
channel_id = "channel-a"
canonical_origin = "https://video.example.test"
[sites.seeds.youtube_atom.enrichment]
videos_url = "https://api.example.test/videos"
channels_url = "https://api.example.test/channels"
[sites.seeds.youtube_atom.enrichment.api]
credential_env = "GHIMERA_TEST_IMPORT_KEY"
credential_header = "X-API-Key"
quota_scope = "cutover"
quota_timezone = "America/Los_Angeles"
daily_units = 40
[sites.seeds.youtube_atom.comments]
threads_url = "https://api.example.test/threads"
replies_url = "https://api.example.test/replies"
[sites.seeds.youtube_atom.comments.api]
credential_env = "GHIMERA_TEST_IMPORT_KEY"
credential_header = "X-API-Key"
quota_scope = "cutover"
quota_timezone = "America/Los_Angeles"
daily_units = 40
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
)");
    const auto provider = json::parse(R"({"id":"same","snippet":{"channelId":"channel-a","channelTitle":"Channel A","title":"Title","description":"Description","publishedAt":"2026-12-09T05:00:00Z","defaultLanguage":"ja"},"contentDetails":{"duration":"PT10S"},"statistics":{"viewCount":"90"}})");
    auto legacy = json::parse(R"({"schema":"ghimera.external-item/1","record_source":"youtube","item_id":"same","url":"https://video.example.test/watch?v=same","title":"Title","text":"Description","language":"ja","published_at":"2026-12-09T05:00:00Z","author":{"id":"channel-a","name":"Channel A","scope":"youtube","followers":100,"location_text":"JP"},"thread":{"post_id":"same","post_kind":"video"},"engagement":{"views":90},"reach":{"basis":"subscribers","value":100},"community":{"id":"channel-a","name":"Channel A","kind":"channel","url":"https://video.example.test/channel/channel-a"},"collected_via":"watchlist","media":{"kind":"video","id":"same","url":"https://video.example.test/watch?v=same","duration_s":10.0,"has_audio":true}})");
    legacy.set("provider_record", provider);
    auto video_snapshot = json::parse(R"({"schema":"ghimera.external-collector-state/1","day":"2026-12-09","written_today":9,"cursor":{"channel-a":["completed"],"_api_pending":{"rolled":{"channel_id":"channel-a","tries":1},"same":{"channel_id":"channel-a","tries":0}},"_channels":{"channel-a":{"at":"2026-12-09T08:00:00+00:00","country":"JP","subscribers":100,"hidden":false}},"_versions":{"same":{"digest":"placeholder","version":6},"completed":{"digest":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","version":9},"rolled":{"digest":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","version":4}}}})");
    video_snapshot.find("cursor")->find("_versions")->find("same")->set("digest", sha256_hex(canonical_bytes(legacy)));
    const auto videos = json::dump(video_snapshot);
    const std::string comments = R"({"schema":"ghimera.external-collector-state/1","day":"2026-12-09","written_today":20,"cursor":{"schema":"ghimera.youtube-comments/1","videos":{"rolled":{"channel_id":"channel-a","channel_title":"Channel A","due":["2026-12-09T08:30:00+00:00"],"seen":{"old":["2026-12-09T06:00:00Z",3],"edit":["2026-12-09T05:00:00Z",8]},"errors":0}}}})";
    const std::string quota = R"({"schema":"ghimera.youtube-quota/1","days":{"2026-12-08":{"units":5,"exhausted_at":"2026-12-08T23:00:00Z"},"2026-12-09":{"units":38}}})";
    const auto preview = import_video_state(spec, "youtube-rss", videos, comments, quota, nullptr, h.clock);
    CHECK(!preview.find("applied")->as_bool());
    auto invalid = json::parse(comments);
    invalid.find("cursor")->find("videos")->find("rolled")->set("channel_id", "unknown");
    bool refused = false;
    try { import_video_state(spec, "youtube-rss", videos, json::dump(invalid), quota, &h.state, h.clock); }
    catch (const std::invalid_argument&) { refused = true; }
    CHECK(refused);
    CHECK(!h.state.has_items(spec.watch_id));
    CHECK(!h.state.control_get("api_quota_imported_units", "cutover:2026-12-09"));

    auto receipt = import_video_state(spec, "youtube-rss", videos, comments, quota, &h.state, h.clock);
    CHECK_EQ(receipt.integer("video_versions"), 3);
    CHECK_EQ(receipt.integer("comment_versions"), 2);
    CHECK_EQ(receipt.integer("pending_videos"), 2);
    CHECK_EQ(receipt.integer("completed_videos"), 1);
    CHECK_EQ(receipt.integer("cached_channels"), 1);
    CHECK_EQ(receipt.integer("comment_rows_written_today"), 20);
    CHECK(import_video_state(spec, "youtube-rss", videos, comments, quota, &h.state, h.clock).find("replayed")->as_bool());
    CHECK_EQ(h.state.written_on("youtube", kCollector, "2026-12-09"), 9);
    CHECK_EQ(h.state.written_on("youtube", std::string(kCollector) + kVideoCommentQuotaSuffix, "2026-12-09"), 20);
    CHECK_EQ(*h.state.control_get("api_quota_imported_units", "cutover:2026-12-09"), "38");
    CHECK(h.state.control_get("api_quota_holds", "cutover:2026-12-08").has_value());

    auto rich = provider;
    rich.set("id", "rolled");
    auto video_page = json::Value::object();
    video_page.set("items", json::Array{rich, provider});
    const std::string endpoint = "https://api.example.test/videos?part=snippet%2Cstatistics%2CrecordingDetails%2CcontentDetails&id=rolled%2Csame";
    h.net.page(endpoint, json::dump(video_page), "application/json");
    h.net.page("https://video.example.test/feed", R"(<feed xmlns="http://www.w3.org/2005/Atom" xmlns:y="http://www.youtube.com/xml/schemas/2015"><entry><y:videoId>completed</y:videoId><title>Completed</title></entry></feed>)", "application/atom+xml");
    const std::string thread_endpoint = "https://api.example.test/threads?part=snippet%2Creplies&videoId=rolled&order=time&maxResults=100&textFormat=plainText";
    h.net.page(thread_endpoint, R"({"items":[{"snippet":{"topLevelComment":{"id":"old","snippet":{"textOriginal":"Existing comment","authorDisplayName":"Viewer","updatedAt":"2026-12-09T06:00:00Z"}}}},{"snippet":{"topLevelComment":{"id":"edit","snippet":{"textOriginal":"Edited comment","authorDisplayName":"Viewer","updatedAt":"2026-12-09T06:00:00Z"}}}}]})", "application/json");
    CHECK(::setenv("GHIMERA_TEST_IMPORT_KEY", "example-fixture-credential", 1) == 0);
    auto result = h.run(spec);
    ::unsetenv("GHIMERA_TEST_IMPORT_KEY");
    CHECK_EQ(result.items.size(), size_t(2));
    std::map<std::string, int64_t> written;
    for (const auto& item : result.items) written.emplace(item.str("item_id"), item.integer("version"));
    CHECK_EQ(written["rolled"], 5);
    CHECK_EQ(written["edit"], 9);
    CHECK_EQ(h.net.count(endpoint), 1);
    CHECK_EQ(h.net.count(thread_endpoint), 1);
    CHECK_EQ(*h.state.control_get("api_quota_units", "cutover:2026-12-09"), "2");
    CHECK(!reserve_api_units(h.state, spec.sites.front().seeds.front().video_channel->enrichment->api, h.clock));
}

TEST(youtube_comment_visits_use_channel_priority_and_oldest_due_before_spending_delivery_room) {
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.youtube"
sources = ["youtube"]
hosts = ["video.example.test", "api.example.test"]
decision = "collect"
robots = "api_terms"
)");
    auto channel = [](const std::string& id, bool priority) {
        return "\n[[sites]]\nsite_id = \"" + id + "\"\n" + R"(hosts = ["video.example.test", "api.example.test"]
[[sites.seeds]]
kind = "youtube_atom"
)" + "url = \"https://video.example.test/" + id + "\"\n[sites.seeds.youtube_atom]\nchannel_id = \"" + id + "\"\n" +
            R"(canonical_origin = "https://video.example.test"
[sites.seeds.youtube_atom.comments]
threads_url = "https://api.example.test/threads"
replies_url = "https://api.example.test/replies"
)" + (priority ? "priority = true\n" : "") + R"([sites.seeds.youtube_atom.comments.api]
credential_env = "GHIMERA_TEST_PRIORITY_KEY"
credential_header = "X-Api-Key"
quota_scope = "priority"
daily_units = 40
cursor_path = "nextPageToken"
cursor_parameter = "pageToken"
)";
    };
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "priorities"
title = "YouTube priority fixture"
record_source = "youtube"
schedule = "0 0 * * *"
)" + channel("later-regular", false) + channel("oldest-regular", false) + channel("priority", true));
    CHECK_EQ(spec.sites.back().seeds.front().video_channel->comments->pages_per_visit, 20);
    CHECK_EQ(spec.sites.back().seeds.front().video_channel->comments->reply_pages_per_visit, 20);
    CHECK_EQ(spec.sites.front().seeds.front().video_channel->comments->pages_per_visit, 5);
    const auto endpoint = [](const std::string& video) {
        return "https://api.example.test/threads?part=snippet%2Creplies&videoId=" + video + "&order=time&maxResults=100&textFormat=plainText";
    };
    for (const auto& [site, age] : {std::pair{&spec.sites[0], 120}, {&spec.sites[1], 600}, {&spec.sites[2], 30}}) {
        const auto& seed = site->seeds.front();
        auto visit = json::Value::object();
        const auto due = h.clock - age;
        visit.set("times", json::Array{json::Value(due)});
        visit.set("progress", json::Value::object());
        h.state.queue_video_visit(video_comment_scope(spec, *site, *seed.video_channel), site->site_id, due, json::dump(visit));
        h.net.page(endpoint(site->site_id), R"({"items":[{"snippet":{"topLevelComment":{"id":")" + site->site_id +
                   R"(-comment","snippet":{"textOriginal":"Public discussion","authorDisplayName":"Viewer"}}}}]})", "application/json");
    }
    CHECK(::setenv("GHIMERA_TEST_PRIORITY_KEY", "priority-fixture-credential", 1) == 0);
    int room = 1;
    RunnerOptions options;
    options.site_workers = 1;
    options.comment_delivery_room = [&] { return room; };
    Runner runner(h.net, h.state, h.pacer, h.decisions, options);
    auto first = runner.run(spec, "priority");
    CHECK_EQ(first.items.size(), size_t(1));
    if (!first.items.empty()) CHECK_EQ(first.items.front().str("item_id"), "priority-comment");
    CHECK_EQ(h.net.count(endpoint("oldest-regular")), 0);
    CHECK_EQ(h.net.count(endpoint("later-regular")), 0);
    h.net.calls.clear();
    room = 4;
    auto second = runner.run(spec, "regular");
    ::unsetenv("GHIMERA_TEST_PRIORITY_KEY");
    CHECK_EQ(second.items.size(), size_t(2));
    auto oldest = std::find(h.net.calls.begin(), h.net.calls.end(), endpoint("oldest-regular"));
    auto later = std::find(h.net.calls.begin(), h.net.calls.end(), endpoint("later-regular"));
    CHECK(oldest != h.net.calls.end() && later != h.net.calls.end() && oldest < later);
    CHECK_EQ(h.net.count(endpoint("priority")), 0);
}

TEST(revisit_distinguishes_late_items_from_completed_comment_scans) {
    const int ages[] = {10, 20, 60};
    const Revisit schedule(ages);
    CHECK_EQ(schedule.next(100, 1).value(), 120);
    CHECK(!schedule.next(100, 3));
    CHECK(!schedule.due(100, -1, 200));
    CHECK(!schedule.due(100, 0, 109.9));
    CHECK(schedule.due(100, 0, 110));
    CHECK(schedule.due(100, 1, 130));
    CHECK(!schedule.due(100, 2, 130));
    CHECK(!schedule.due(100, 3, 200));
    CHECK_EQ(schedule.after_scan(100, 110).value(), 120);
    CHECK_EQ(schedule.after_scan(100, 130).value(), 160);
    CHECK(!schedule.after_scan(100, 160));
    CHECK(!Revisit({}).after_scan(100, 100));
}

TEST(local_gateway_status_respects_scope_limits_and_human_verification) {
    FakeWire wire;
    wire.answer = [](const FakeWire::Call& call) {
        CHECK_EQ(call.policy.endpoint,std::string("http://127.0.0.1:8191/"));
        CHECK_EQ(call.request.method,std::string("GET"));
        CHECK(call.request.body.empty() && call.request.query.empty() && call.request.headers.empty());
        return FakeWire::json(R"({"msg":"FlareSolverr is ready!","version":"v3.5.2","secret":"never logged"})");
    };
    const auto examples = kFix + "/../../../examples/";
    auto config = gateway_settings(examples + "challenges.toml");
    GatewayStatus gateway(config,wire);
    CHECK(gateway.covers("https://publisher.example/approved"));
    CHECK(!gateway.covers("https://other.publisher.example/"));
    CHECK(!gateway.covers("https://user@publisher.example/"));
    CHECK(!gateway.covers("http://publisher.example/"));
    for (const auto* endpoint : {"http://127.0.0.1:8191/v1?x", "http://remote.test:8191/v1",
            "http://127.0.0.1:8191@other.test:8191/v1","http://127.0.0.1:8191/other"}) {
        auto bad = config;
        bad.set("endpoint",endpoint);
        CHECK_THROWS(GatewayStatus(bad,wire));
    }
    std::atomic<int> count{0};
    CHECK_EQ(gateway.probe(count,[]{return true;}).str("status"),std::string("cancelled"));
    CHECK(wire.calls.empty());
    Harness h;
    h.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "approved"
sources = ["outlet_fetch"]
hosts = ["publisher.example"]
decision = "collect"
robots = "obey"
)");
    const auto spec = load_spec_toml(R"(schema = "ghimera.watch/2"
watch_id = "gateway"
title = "Synthetic verification"
record_source = "outlet_fetch"
schedule = "0 * * * *"
[[sites]]
site_id = "source"
hosts = ["publisher.example"]
seeds = [{url = "https://publisher.example/report",kind = "item"}]
)");
    const std::string path = "https://publisher.example/report";
    h.net.page("https://publisher.example/robots.txt","User-agent: *\nAllow: /\n","text/plain");
    h.net.page(path,"<div class=\"cf-turnstile\"></div>","text/html",403);
    RunnerOptions options;
    options.egress = "test-node";
    options.robots = h.robots;
    options.gateway = &gateway;
    Runner runner(h.net,h.state,h.pacer,h.decisions,options);
    const auto result = runner.run(spec,"verify");
    CHECK(result.items.empty() && result.receipt.has("gateway_checks"));
    const auto& check = result.receipt.find("gateway_checks")->as_array().at(0);
    CHECK_EQ(check.str("status"),std::string("ready"));
    CHECK_EQ(check.str("action"),std::string("held_for_operator"));
    CHECK(json::dump(result.receipt).find("never logged") == std::string::npos);
    CHECK_EQ(h.net.count(path),1);
    CHECK_EQ(wire.calls.size(),1u);
    CHECK(runner.run(spec,"still-held").items.empty());
    CHECK_EQ(h.net.count(path),1);
    CHECK_EQ(wire.calls.size(),1u);
    for (const auto* name : {"challenges-byparr.toml","challenges-byparr-modern.toml"}) {
        auto other = gateway_settings(examples + name);
        GatewayStatus byparr(other,wire);
        count = 0;
        wire.answer = [&](const FakeWire::Call&) {
            return FakeWire::json("{\"msg\":\"Byparr is ready!\",\"version\":\"" + other.str("provider_version") + "\"}");
        };
        CHECK_EQ(byparr.probe(count).str("status"),std::string("ready"));
        wire.answer = [](const FakeWire::Call&) { return FakeWire::json(R"({"msg":"Byparr is ready!","version":"other"})"); };
        CHECK_EQ(byparr.probe(count).str("status"),std::string("version_mismatch"));
        CHECK_EQ(byparr.probe(count).str("status"),std::string("attempt_limit"));
    }
    count = 0;
    wire.answer = [](const FakeWire::Call&) {
        return FakeWire::json(R"({"msg":"FlareSolverr is ready for maintenance","version":"v3.5.2"})");
    };
    CHECK_EQ(gateway.probe(count).str("status"),std::string("unverified_provider"));
    wire.answer = [](const FakeWire::Call&) {
        return FakeWire::json(R"({"msg":"FlareSolverr is ready!","message":"offline","version":"v3.5.2"})");
    };
    CHECK_EQ(gateway.probe(count).str("status"),std::string("invalid_status"));
    count = 0;
    bool stopped = false;
    wire.answer = [&](const FakeWire::Call&) {
        stopped = true;
        return FakeWire::json(R"({"msg":"FlareSolverr is ready!","version":"v3.5.2"})");
    };
    CHECK_EQ(gateway.probe(count,[&]{ return stopped; }).str("status"),std::string("cancelled"));
    count = 0;
    wire.answer = [](const FakeWire::Call&) { return FakeWire::json("sensitive",302); };
    CHECK_EQ(gateway.probe(count).str("status"),std::string("unavailable"));
    wire.answer = [](const FakeWire::Call&) -> ServiceResponse { throw ServiceError("sensitive"); };
    CHECK_EQ(gateway.probe(count).str("status"),std::string("unavailable"));
}
