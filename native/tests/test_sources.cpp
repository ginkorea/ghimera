// How a question's run comes by its pages: the recipe's routes, sessions, pacing, feeds, kept originals and the two
// browsers, each on its own and in whole research jobs on made-up pages. No site is asked.
#include <unistd.h>

#include <condition_variable>
#include <filesystem>
#include <future>
#include <thread>
#include <sstream>

#include "browser_fakes.hpp"
#include "credentials.hpp"
#include "coverage.hpp"
#include "api_page.hpp"
#include "discovery_links.hpp"
#include "made_documents.hpp"
#include "ocr.hpp"
#include "pace.hpp"
#include "profiles.hpp"
#include "page_record.hpp"
#include "page_collector.hpp"
#include "pdfium.hpp"
#include "policy.hpp"
#include "record_shapes.hpp"
#include "research_check.hpp"
#include "research_fakes.hpp"
#include "run_tools.hpp"
#include "runner_pages.hpp"
#include "site_discovery.hpp"
#include "source_feeds.hpp"
#include "source_rules.hpp"
#include "source_versions.hpp"
#include "testing.hpp"

using namespace ghn::research;
using ghn::ai::fields;
using ghn::json::Array;

namespace {

using browser_fakes::holds;
using browser_fakes::refused;

const std::string kOnion = "duckduckgogg42xjoc72x3sjasowoarfbgcmvfimaftt6twagswzczad.onion";

ghn::Response answer(const std::string& body, const std::string& type = "text/html; charset=utf-8", int status = 200, const std::string& location = "") {
    ghn::Response r;
    r.status = status;
    r.body = body;
    r.headers["content-type"] = type;
    if (!location.empty()) r.headers["location"] = location;
    return r;
}
std::string words(const std::string& title, const std::string& text) {
    return "<html><head><title>" + title + "</title></head><body><article><h1>" + title + "</h1><p>" + text + "</p><p>" + text + "</p></article></body></html>";
}

// RunnerPages by itself, over a made-up net.
struct Pages : ghn::Transport {
    std::string dir = temp_dir();
    std::map<std::string, std::vector<ghn::Response>> web;  // the last answer stays
    std::vector<ghn::FetchRequest> requests;
    std::function<void()> asking = [] {};
    std::vector<double> waits;
    std::atomic<double> clock = 1800000000.0;
    ghn::State state{dir + "/state", true};
    ghn::Pacer pacer{state, 4, [this] { return clock.load(); }, [this](double s) { waits.push_back(s), clock = clock + s; }, 11, 1e9};
    ghn::Decisions decisions;
    ghn::RunnerOptions options;
    ghn::ai::MemoryLog log;
    ghn::ai::RunSpend spend;
    ghn::ai::Scope scope{{"site.test", "other.test", kOnion}, {"text/html"}};

    Pages() {
        decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"t\"\nsources = [\"web_news\"]\nhosts = [\"site.test\", \"other.test\", \"" + kOnion + "\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
    }
    ghn::Response get(const ghn::FetchRequest& request) override {
        if (!request.url.ends_with("/robots.txt")) asking();
        requests.push_back(request);
        auto found = web.find(request.url);
        auto r = found == web.end() ? answer("", "text/plain", 404) : found->second.front();
        if (found != web.end() && found->second.size() > 1) found->second.erase(found->second.begin());
        r.url = r.final_url = request.url;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "none"; }
    ghn::ai::RunnerPages over(ghn::ai::RunnerPages::Settings settings) { return {*this, state, pacer, decisions, options, std::move(settings)}; }
    ghn::ai::KeptPage read(ghn::ai::RunnerPages& pages, const std::string& url) {
        auto page = pages.fetch(url, scope, log, spend);
        pages.read(page);
        return page;
    }
    std::string row(size_t i) const {
        const auto& r = *log.rows().at(i);
        return r.str("event") + " " + r.str("url") + " " + (r.str("refusal").empty() ? std::to_string(r.integer("status")) : r.str("refusal"));
    }
    const ghn::FetchRequest& request(const std::string& url) const {
        for (auto i = requests.size(); i-- > 0;) if (requests[i].url == url) return requests[i];
        throw std::runtime_error("nobody asked for " + url);
    }
};

json::Value way(const std::string& rules = "", bool turns = false, const char* route = "direct", bool dark = true) {
    return ghn::toml_to_json("schema = \"chimera.transport/1\"\ndefault_route = \"" + std::string(route) + "\"\nrules = [" + rules + "]\nallow_cross_network_redirects = " + (turns ? "true" : "false") +
                             "\nallow_route_change_redirects = " + (turns ? "true" : "false") + "\n[tor]\nschema = \"chimera.tor/1\"\nproxy_endpoint = \"socks5h://127.0.0.1:9050\"\nbridge_directory = \"/run/b\"\nconnect_timeout_seconds = 30.0\n"
                             "allow_open_web = true\nallow_onion = " + (dark ? "true" : "false") + "\nallowed_ports = [80, 443]\nisolation = \"request\"\n");
}

std::string code_of(const std::function<void()>& work) {
    try { work(); } catch (const ghn::AiError& e) { return e.code; } catch (const std::exception& e) { return e.what(); }
    return "";
}

const Value* only(const Value& result, const char* key) {  // the one row of the log with it
    const Value* found = nullptr;
    for (const auto& row : result.find("harvest")->find("ledger")->as_array())
        if (ghn::record::given(row, key)) { CHECK(!found); found = &row; }
    CHECK(found);
    return found;
}
Value document(const Value& result, const std::string& url) {
    for (const auto& one : result.find("harvest")->find("documents")->as_array()) if (one.str("url") == url) return one;
    throw std::runtime_error("no page " + url);
}

struct SourceJobs : Jobs {
    using Jobs::Jobs;
    bool sound() {
        std::ostringstream out, err;
        const int code = research_command({"--check", dir + "/out", "--with-records"}, out, err, {});
        if (code) std::cerr << out.str() << err.str();
        return code == 0;
    }
    // The finished result with one of its log's rows changed.
    std::string changed(const std::function<void(Value& row)>& change) {
        auto result = sealed().result;
        auto harvest = *result.find("harvest");
        auto rows = harvest.find("ledger")->as_array();
        for (auto& row : rows) change(row);
        harvest.set("ledger", rows);
        result.set("harvest", harvest);
        try { check_result(result); } catch (const std::exception& e) { return e.what(); }
        return "";
    }
};

}  // namespace

TEST(feeds_and_json_lists_are_read_as_the_python_core_reads_them) {
    const auto cases = ghn::json::parse(ghn::read_file(std::string(GHN_FIXTURES) + "/source_feeds.json"));
    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& one = cases.as_array()[i];
        Value feed;
        try { feed = ghn::ai::read_feed(one.str("raw"), "https://example.org/list/feed", one.str("content_type"), ghn::ai::read_source_feeds(*one.find("policy"))); } catch (const std::exception&) {}
        if (!(feed == *one.find("evidence"))) std::cerr << "  feed " << i << ": " << ghn::json::dump(feed) << "\n";
        CHECK(feed == *one.find("evidence"));
        if (feed.is_null()) continue;
        CHECK_EQ(ghn::ai::feed_title(feed), one.str("title"));
        CHECK_EQ(ghn::ai::feed_text(feed), one.str("text"));
        Array links;
        for (const auto& [url, said] : ghn::ai::feed_links(feed)) links.push_back(Array{url, said});
        CHECK(Value(links) == *one.find("links"));
    }
    auto policy = *cases.as_array()[0].find("policy");
    policy.set("max_text_chars", 60);
    policy.set("max_field_chars", 60);
    CHECK_THROWS(ghn::ai::read_feed(cases.as_array()[0].str("raw"), "https://example.org/", "application/rss+xml", policy));
    policy.set("max_field_chars", 61);
    CHECK_THROWS(ghn::ai::read_source_feeds(policy));  // more for a field than for all of it
    policy = *cases.as_array()[5].find("policy");
    policy.set("formats", Array{"json_feed"});
    CHECK_THROWS(ghn::ai::read_source_feeds(policy));  // [site_api] is of json_api
}

TEST(a_recipes_pages_go_over_the_route_it_names) {
    Pages d;
    d.web["https://site.test/a"] = {answer(words("Near", "Over the open web."))};
    d.web["https://other.test/b"] = {answer(words("Far", "Through the other road."))};
    d.web["http://" + kOnion + "/c"] = {answer(words("Dark", "In the dark."))};
    d.web["https://site.test/turn"] = {answer("", "text/html", 302, "https://other.test/b")};
    ghn::ai::RunnerPages::Settings settings;
    settings.transport = ghn::ai::read_transport(way("{ host = \"other.test\", route = \"tor\" }"));
    auto pages = d.over(settings);
    CHECK_EQ(d.read(pages, "https://site.test/a").about.find("transport")->str("target_dns"), "local_pinned");
    CHECK_EQ(d.request("https://site.test/a").proxy, "");
    const auto far = d.read(pages, "https://other.test/b");
    CHECK_EQ(far.about.find("transport")->str("mode") + " " + far.about.find("transport")->str("network_class") + " " + far.about.find("transport")->str("target_dns"), "tor open_web tor_remote_pinned");
    const auto first = d.request("https://other.test/b"), rules = d.request("https://other.test/robots.txt");
    CHECK_EQ(first.proxy, "socks5h://127.0.0.1:9050");
    CHECK_EQ(rules.proxy, "socks5h://127.0.0.1:9050");
    CHECK(first.tor_check && first.connect_timeout == 30);
    d.read(pages, "https://other.test/b");
    CHECK(d.request("https://other.test/b").isolation != first.isolation);  // a circuit of its own each time
    CHECK_EQ(d.read(pages, "http://" + kOnion + "/c").about.find("transport")->str("target_dns"), "onion_no_dns");
    // From one road to the other only when the recipe says so.
    const auto asked = d.requests.size();
    CHECK_EQ(code_of([&] { d.read(pages, "https://site.test/turn"); }), "out_of_scope");
    CHECK_EQ(d.requests.size(), asked + 1);
    settings.transport = ghn::ai::read_transport(way("{ host = \"other.test\", route = \"tor\" }", true));
    auto turning = d.over(settings);
    const auto turned = d.read(turning, "https://site.test/turn");
    CHECK_EQ(turned.url + " " + turned.about.find("transport")->str("mode"), "https://other.test/b tor");
    // An onion site is never asked for without Tor, and not where its rules leave it out.
    auto plain = d.over({});
    CHECK_EQ(code_of([&] { d.read(plain, "http://" + kOnion + "/c"); }), "tor_required");
    settings.transport = ghn::ai::read_transport(way("", false, "tor", false));
    auto open = d.over(settings);
    CHECK_EQ(code_of([&] { d.read(open, "http://" + kOnion + "/c"); }), "out_of_scope");
    CHECK(holds(refused([] { ghn::ai::read_transport(way("{ host = \"" + kOnion + "\", route = \"direct\" }")); }), "only be read through Tor"));
    auto far_away = way();
    far_away.find("tor")->set("proxy_endpoint", "socks5h://10.0.0.1:9050");
    CHECK(holds(refused([&] { ghn::ai::read_transport(far_away); }), "on this machine"));
}

TEST(a_session_goes_to_the_pages_its_policy_names_and_to_no_other) {
    ::setenv("GHN_TEST_SESSION", "Bearer secret-1", 1);
    const auto policy = [](const char* id, const char* paths) {
        return ghn::json::parse(std::string("{\"schema\": \"chimera.source-session/1\", \"session_id\": \"") + id + "\", \"origin\": \"https://site.test\", \"path_prefixes\": " + paths + ", \"header_names\": [\"authorization\"], \"allow_http\": false}");
    };
    ghn::ai::RunnerPages::Settings settings;
    settings.sessions = ghn::ai::read_sessions(Array{policy("members", "[\"/in\"]")});
    CHECK_THROWS(ghn::ai::check_sessions_bound(settings.sessions));
    ghn::CredentialBindings bindings;
    bindings.sources["members"] = {{"authorization", "GHN_TEST_SESSION"}};
    ghn::bind_credentials(bindings);
    const std::shared_ptr<void> undo(nullptr, [](void*) { ghn::bind_credentials({}); });
    ghn::ai::check_sessions_bound(settings.sessions);
    Pages d;
    d.web["https://site.test/in/a"] = {answer("", "text/html", 302, "/out/b")};
    d.web["https://site.test/out/b"] = {answer("", "text/html", 302, "/in/c")};
    d.web["https://site.test/in/c"] = {answer(words("Members", "What only members read."))};
    d.web["https://site.test/inside"] = {answer(words("Open", "What everyone reads."))};
    auto pages = d.over(settings);
    const auto page = d.read(pages, "https://site.test/in/a");
    CHECK_EQ(page.about.find("source_session")->str("request_url"), "https://site.test/in/c");
    CHECK_EQ(page.about.find("source_session")->str("policy_digest"), ghn::record::digest(settings.sessions[0]));
    CHECK_EQ(d.request("https://site.test/in/a").credentials.size(), 1u);
    CHECK_EQ(d.request("https://site.test/in/a").credentials[0].value, "Bearer secret-1");
    CHECK(d.request("https://site.test/out/b").credentials.empty());
    CHECK(d.request("https://site.test/robots.txt").credentials.empty());
    CHECK(!d.read(pages, "https://site.test/inside").about.has("source_session"));
    CHECK_EQ(d.spend.fetches.load(), 4LL);  // each address of a redirect is a request of its own
    for (const auto* row : d.log.rows()) CHECK(!holds(ghn::json::dump(*row), "secret-1"));
    ::unsetenv("GHN_TEST_SESSION");
    CHECK_EQ(code_of([&] { d.read(pages, "https://site.test/in/c"); }), "source_session_unavailable");
    CHECK(holds(refused([&] { ghn::ai::read_sessions(Array{policy("a", "[\"/in\"]"), policy("b", "[\"/in/deep\"]")}); }), "reaches the pages of a"));
}

TEST(a_recipes_words_pacing_and_limits_hold_for_every_page) {
    const auto recipe = ghn::toml_to_json(
        "user_agent = \"Ghimera/1 (contact: owner@example.invalid)\"\nper_host_delay_seconds = 3.0\nretry_budget = 1\n[http]\nmax_response_bytes = 4000\nmax_header_bytes = 9000\nmax_redirects = 1\n"
        "[cadence]\nschema = \"ghimera.cadence/1\"\njitter_seconds = 2.0\nthrottle_statuses = [420]\nthrottle_base_seconds = 50.0\nthrottle_multiplier = 3.0\nmax_backoff_seconds = 500.0\nrespect_retry_after = false\n");
    Pages d;
    d.web["https://site.test/slow"] = {answer("", "text/html", 420), answer(words("Slow", "It came at the second try."))};
    d.web["https://site.test/busy"] = {answer("", "text/html", 420)};
    d.web["https://site.test/long"] = {answer(words("Long", "x"))};
    d.web["https://site.test/long"].front().truncated = true;
    d.web["https://site.test/1"] = {answer("", "text/html", 302, "/2")};
    d.web["https://site.test/2"] = {answer("", "text/html", 302, "/3")};
    auto pages = d.over(ghn::ai::page_settings(recipe));
    CHECK_EQ(d.read(pages, "https://site.test/slow").title, "Slow");
    const auto asked = d.request("https://site.test/slow");
    CHECK_EQ(asked.user_agent, "Ghimera/1 (contact: owner@example.invalid)");
    CHECK_EQ(d.request("https://site.test/robots.txt").user_agent, asked.user_agent);
    CHECK_EQ(std::to_string(asked.max_bytes) + " " + std::to_string(asked.max_header_bytes), "4000 9000");
    CHECK_EQ(d.row(0) + ", " + d.row(1), "fetch https://site.test/slow 420, fetch https://site.test/slow 200");  // every request has its row
    CHECK(*std::max_element(d.waits.begin(), d.waits.end()) >= 50);
    CHECK(std::all_of(d.waits.begin(), d.waits.end(), [](double s) { return s <= 5 || s >= 49; }));  // three to five seconds between two pages
    CHECK_EQ(code_of([&] { d.read(pages, "https://site.test/busy"); }), "fetch_failed");
    CHECK_EQ(std::count_if(d.requests.begin(), d.requests.end(), [](const auto& one) { return one.url == "https://site.test/busy"; }), 2L);  // retry_budget = 1
    CHECK_EQ(code_of([&] { d.read(pages, "https://site.test/long"); }), "bound_exceeded");
    CHECK_EQ(d.log.rows().back()->str("refusal"), "bound_exceeded");
    CHECK_EQ(code_of([&] { d.read(pages, "https://site.test/1"); }), "out_of_scope");  // a second redirect
    // What this program's reader cannot do as told is refused when the recipe is read.
    auto wrong = recipe;
    wrong.set("retry_budget", 6);
    CHECK(holds(refused([&] { ghn::ai::page_settings(wrong); }), "max_retries"));
    wrong = recipe;
    wrong.set("user_agent", "two\nlines");
    CHECK_THROWS(ghn::ai::page_settings(wrong));
    wrong = recipe;
    wrong.find("cadence")->set("throttle_base_seconds", 501.0);
    CHECK(holds(refused([&] { ghn::ai::page_settings(wrong); }), "at most max_backoff_seconds"));
}

TEST(a_recipes_pruning_fast_reader_and_recovery_reach_the_page_reader) {
    const std::string menu = "<div>" + [] { std::string out; for (int i = 0; i < 30; ++i) out += "<a href='/m" + std::to_string(i) + "'>Menu entry</a> "; return out; }() + "</div>";
    const std::string page = "<html><head><title>T</title></head><body><main>" + menu + "<div><p>" + std::string("The harbour opened its new quay today, said the mayor, and ships came in. ") + "The second quay follows in the spring of next year, she added.</p></div></main></body></html>";
    const auto text_with = [&](const std::string& more, const std::string& body) {
        Pages d;
        d.web["https://site.test/a"] = {answer(body)};
        auto pages = d.over(ghn::ai::page_settings(ghn::toml_to_json("[extraction]\n" + more)));
        const auto read = d.read(pages, "https://site.test/a");
        CHECK_EQ(read.parse.str("raw_markdown_sha256") != read.parse.str("text_sha256"), more.find("fast_reader") == std::string::npos && more.find("pruning") != std::string::npos);

        return read.text;
    };
    const std::string pruning = "pruning_threshold = 0.9\npruning_threshold_type = \"fixed\"\nmin_word_threshold = 0\ntimeout_seconds = 20.0\n";
    CHECK(holds(text_with("max_links = 100\n", page), "Menu entry"));
    const auto pruned = text_with(pruning, page);
    CHECK(holds(pruned, "opened its new quay") && !holds(pruned, "Menu entry"));
    CHECK(holds(text_with(pruning + "fast_reader = { schema = \"ghimera.fast-reader/1\", min_text_chars = 50 }\n", page), "Menu entry"));  // the quick reading was enough
    const std::string profile = "profiles = [{ profile_id = \"p\", host = \"site.test\", body = \"#story\", title = \"\", byline = \"\", date = \"\" }]\n";
    CHECK(holds(text_with(profile, page), "opened its new quay"));  // a page without its own place is read by the general rules
    CHECK(holds(text_with(profile + "recovery = { schema = \"chimera.extraction-recovery/1\", mode = \"generic_once\" }\n", page), "opened its new quay"));
    CHECK_EQ(code_of([&] { text_with(profile + "recovery = { schema = \"chimera.extraction-recovery/1\", mode = \"disabled\" }\n", page); }), "locator_drift");
}

TEST(a_page_that_came_before_a_stop_is_read_from_its_bytes) {
    Pages d;
    const std::string latin = "<html><head><title>Caf\xe9</title></head><body><article><p>Le caf\xe9 du port est ouvert toute l'ann\xe9" "e, dit-on ici.</p><a href='/next'>la suite</a></article></body></html>";
    d.web["https://site.test/a"] = {answer(latin, "text/html; charset=iso-8859-1")};
    d.web["https://site.test/js"] = {answer("<html><body>You need to enable JavaScript to run this app. script src=\"https://site.test/app.js\"", "text/html; charset=utf-8")};
    d.web["https://site.test/app.js"] = {answer("<p>What the script wrote about the harbour today.</p>", "text/javascript")};
    ghn::SealedBrowser browser(browser_fakes::sealed(d.dir + "/work"));
    d.options.browser = &browser;
    auto pages = d.over({});
    for (const char* name : {"a", "js"}) {
        const auto first = d.read(pages, "https://site.test/" + std::string(name));
        ghn::ai::KeptPage again;  // as Collection has it from the run's store
        again.url = first.url, again.raw = first.raw, again.sha256 = first.sha256, again.response = first.response;
        for (const char* key : {"transport", "rendered"}) if (first.about.has(key)) again.about.set(key, *first.about.find(key));
        const auto asked = d.requests.size();
        auto later = d.over({});
        later.read(again);
        CHECK_EQ(d.requests.size(), asked);
        CHECK_EQ(again.text, first.text);
        CHECK(again.parse == first.parse);
        CHECK_EQ(again.links.size(), first.links.size());
        if (std::string(name) == "a") CHECK(holds(first.text, "caf\u00e9 du port"));
        else CHECK(holds(first.text, "What the script wrote") && first.parse.str("rendered_sha256") == first.about.find("rendered")->str("html_sha256"));
    }
}

// ── whole jobs ──

TEST(a_research_run_reads_a_feed_and_follows_its_entries) {
    SourceJobs d;
    const auto cases = ghn::json::parse(ghn::read_file(std::string(GHN_FIXTURES) + "/source_feeds.json"));
    d.answers["https://example.org/start"] = answer("<rss version=\"2.0\"><channel><title>Harbour bureau</title><item><title>ports of the bureau</title><link>https://example.org/more</link><description>The bureau spoke about new ports.</description></item></channel></rss>", "application/rss+xml");
    CHECK_EQ(d.run(d.job()), 1);
    CHECK_EQ(std::count(d.asked.begin(), d.asked.end(), "https://example.org/more"), 0L);  // without [source_feeds] it is no page
    SourceJobs with;
    with.answers = d.answers;
    with.recipe.set("source_feeds", *cases.as_array()[0].find("policy"));
    CHECK_EQ(with.run(with.job()), 1);
    with.table("research").set("content_types", Array{"text/html", "application/rss+xml", "application/pdf"});
    std::filesystem::remove_all(with.dir + "/out"), std::filesystem::remove_all(with.dir + "/runs/r1");
    CHECK_EQ(with.run(with.job()), 2);
    CHECK(holds(with.complaint, "application/pdf needs [document_extraction]"));
    with.table("research").set("content_types", Array{"text/html", "application/rss+xml"});
    CHECK_EQ(with.run(with.job()), 0);
    CHECK_EQ(with.complaint, "");
    const auto result = with.sealed().result;
    const auto* row = only(result, "source_feed");
    CHECK_EQ(row->str("reason"), "source-feed-parser/1");
    CHECK(*document(result, "https://example.org/start").find("extracted")->find("source_feed") == *row->find("source_feed"));
    document(result, "https://example.org/more");
    CHECK(with.sound());
    CHECK(!with.changed([](Value& one) { if (ghn::record::given(one, "source_feed")) one.find("source_feed")->find("policy")->set("max_links", 3); }).empty());
}

TEST(a_kept_original_is_used_again_when_the_site_says_that_it_still_holds) {
    SourceJobs d;
    d.more = {"--state", d.dir + "/shared"};
    d.recipe.set("source_refresh", fields({{"schema", "ghimera.source-refresh/1"}, {"directory", d.dir + "/versions"}, {"create_if_missing", true}, {"urls", Array{"https://example.org/start"}}, {"max_versions", 10},
                                           {"max_record_bytes", 1000000}, {"max_store_bytes", 10000000}, {"max_validator_age_seconds", 100000.0}, {"database_timeout_seconds", 5.0}}));
    auto page = answer(d.pages["https://example.org/start"]);
    page.headers["etag"] = "\"v1\"";
    page.headers["set-cookie"] = "secret=1";
    d.answers["https://example.org/start"] = page;
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    CHECK(!document(d.sealed().result, "https://example.org/start").has("source_refresh"));
    // Another run, which shares only what the sites were asked and the store of originals.
    d.answers["https://example.org/start"] = answer("", "text/html", 304);
    d.clock = d.clock + 1000;
    auto next = d.job();
    next.set("run_id", "r2");
    next.set("output_directory", d.dir + "/out2");
    d.requests.clear();
    CHECK_EQ(d.run(next), 0);  // and it reads the same pages, although the shared memory knows them
    CHECK_EQ(d.complaint, "");
    bool conditional = false;
    for (const auto& one : d.requests)
        for (const auto& [name, value] : one.headers) conditional |= one.url == "https://example.org/start" && name == "If-None-Match" && value == "\"v1\"";
    CHECK(conditional);
    std::filesystem::remove_all(d.dir + "/out"), std::filesystem::rename(d.dir + "/out2", d.dir + "/out");
    const auto result = d.sealed().result;
    const auto* row = only(result, "source_refresh");
    CHECK_EQ(row->str("event") + " " + row->str("reason"), "policy source_refresh_revalidated");
    const auto& before = result.find("harvest")->find("ledger")->as_array()[static_cast<size_t>(row->integer("sequence")) - 1];
    CHECK_EQ(before.str("event") + " " + std::to_string(before.integer("status")), "fetch 304");
    const auto kept = document(result, "https://example.org/start");
    CHECK(*kept.find("source_refresh") == *row->find("source_refresh"));
    CHECK_EQ(ghn::record::unpack(kept.str("raw")), d.pages["https://example.org/start"]);
    CHECK_EQ(result.find("harvest")->find("documents")->size(), 3u);
    CHECK(!holds(ghn::json::dump(result), "secret=1"));
    CHECK(d.sound());
    CHECK(holds(d.changed([](Value& one) { if (one.integer("status") == 304) one.set("status", 200); }), "still holds"));
}

TEST(a_research_run_uses_its_sessions_and_says_so_without_the_secret) {
    ::setenv("GHN_TEST_SESSION", "Bearer secret-2", 1);
    const std::shared_ptr<void> undo(nullptr, [](void*) { ghn::bind_credentials({}); ::unsetenv("GHN_TEST_SESSION"); });
    SourceJobs d;
    d.recipe.set("source_sessions", Array{fields({{"schema", "chimera.source-session/1"}, {"session_id", "members"}, {"origin", "https://example.org"}, {"path_prefixes", Array{"/lead"}}, {"header_names", Array{"authorization"}}, {"allow_http", false}})});
    CHECK_EQ(d.run(d.job()), 2);
    CHECK(holds(d.complaint, "does not hold the headers of the session members"));
    write_file_atomic(d.dir + "/bindings.json", R"({"schema": "chimera.command-credentials/1", "sources": [{"session_id": "members", "headers": [{"name": "authorization", "environment_variable": "GHN_TEST_SESSION"}]}]})");
    auto job = d.job();
    job.set("bindings_path", d.dir + "/bindings.json");
    CHECK_EQ(d.run(job), 0);
    CHECK_EQ(d.complaint, "");
    const auto result = d.sealed().result;
    CHECK_EQ(only(result, "source_session")->str("url"), "https://example.org/lead");
    CHECK_EQ(document(result, "https://example.org/lead").find("source_session")->str("session_id"), "members");
    CHECK(!holds(ghn::json::dump(result), "secret-2"));
    CHECK(d.sound());
    CHECK(holds(d.changed([](Value& one) { if (ghn::record::given(one, "source_session")) one.set("url", "https://example.org/other"); }), "session"));
}

TEST(a_research_run_through_tor_says_which_way_each_page_came) {
    SourceJobs d;
    d.recipe.set("transport", way("", false, "tor"));
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    for (const auto& request : d.requests) CHECK_EQ(request.proxy, "socks5h://127.0.0.1:9050");
    CHECK_EQ(document(d.sealed().result, "https://example.org/lead").find("transport")->str("mode"), "tor");
    CHECK(d.sound());
    CHECK(holds(d.changed([](Value& one) { if (one.str("route") == "tor") one.set("route", "http"), one.find("transport")->set("mode", "direct"); }), "another route"));
}

TEST(a_research_run_has_the_scripts_of_a_page_run_in_its_sealed_browser) {
    SourceJobs d;
    d.answers["https://example.org/more"] = answer("<html><body>You need to enable JavaScript to run this app. script src=\"https://example.org/app.js\"");
    d.answers["https://example.org/app.js"] = answer("<article><p>Ports are described by the bureau in this longer report about ports.</p></article>", "text/javascript");
    d.recipe.set("browser", browser_fakes::sealed(d.dir + "/work"));
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    const auto result = d.sealed().result;
    const auto* row = only(result, "rendered");
    const auto page = document(result, "https://example.org/more");
    CHECK(*page.find("rendered") == *row->find("rendered"));
    CHECK(holds(page.find("extracted")->str("text"), "described by the bureau"));
    CHECK_EQ(page.find("extracted")->find("extraction")->str("rendered_sha256"), page.find("rendered")->str("html_sha256"));
    CHECK_EQ(std::count(d.asked.begin(), d.asked.end(), "https://example.org/app.js"), 1L);
    CHECK(d.sound());
    // A page whose rendering does not fit the log is refused, not kept without its proof.
    SourceJobs small;
    small.answers = d.answers;
    small.recipe.set("browser", *d.recipe.find("browser"));
    small.answers["https://example.org/more"].body += std::string(9000, 'x');
    small.table("journal").set("max_record_bytes", 16000);
    small.table("model_work").find("results")->set("max_result_bytes", 8000);
    small.run(small.job());
    CHECK(small.complaint.empty() || holds(small.complaint, "max_record_bytes"));
}

TEST(a_research_run_reads_through_the_persons_browser_and_asks_them_at_a_login) {
    SourceJobs d;
    browser_fakes::FakeTab tab;
    for (const char* name : {"start", "lead"}) tab.web["https://example.org/" + std::string(name)] = {d.pages["https://example.org/" + std::string(name)]};
    tab.web["https://example.org/more"] = {browser_fakes::kLogin};
    d.browser = tab.connect();
    auto policy = browser_fakes::asks(browser_fakes::person(), 1, 0.3);
    policy.set("origins", Array{browser_fakes::origin("https://example.org", {"/"})});
    d.recipe.set("human_browser", policy);
    auto settings = *ghn::json::parse(ghn::read_file(std::string(GHN_FIXTURES) + "/research_golden.json")).find("runs")->as_array().at(1).find("recipe")->find("graph");
    settings.set("sink_path", d.dir + "/graph");
    d.recipe.set("graph", settings);
    CHECK_EQ(d.run(d.job()), 2);
    CHECK(holds(d.complaint, "needs [human_assistance]"));
    auto job = d.job();
    const auto terminal = fields({{"schema", "ghimera.terminal-assistance/1"}, {"max_response_bytes", 200}, {"max_response_attempts", 2}});
    job.set("human_assistance", terminal);
    CHECK_EQ(d.run(job), 2);
    CHECK(holds(d.complaint, "ghimera.collector-command/3"));
    job.set("schema", "ghimera.collector-command/3");
    check_job(ghn::record::read("CommandOptions", job));
    job.erase("human_assistance");
    CHECK_THROWS(check_job(ghn::record::read("CommandOptions", job)));
    job = d.job();
    job.set("human_assistance", fields({{"schema", "ghimera.assistance-directory/1"}, {"directory", d.dir + "/help"}}));
    CHECK_EQ(d.run(job), 1);  // a site that asks for a login is left alone from there on
    CHECK_EQ(d.complaint, "");
    CHECK(std::none_of(d.asked.begin(), d.asked.end(), [](const auto&) { return true; }));  // no page was asked for beside the tab
    const auto result = d.sealed().result;
    const auto page = document(result, "https://example.org/start");
    CHECK_EQ(page.find("human_browser")->str("final_url"), page.str("url"));
    CHECK(!ghn::record::given(page, "transport"));
    const auto* asked = only(result, "human_assistance");
    CHECK_EQ(asked->str("url") + " " + asked->str("refusal") + " " + asked->find("human_assistance")->as_array()[0].str("action"), "https://example.org/more login_wall timeout");
    // A move is counted when it is entered, and the page it led to is not counted again.
    long long moves = 0, reads = 0;
    for (const auto& row : result.find("harvest")->find("ledger")->as_array()) moves += ghn::record::given(row, "browser_action"), reads += row.str("route") == "human_browser_dom";
    CHECK_EQ(moves, 2);
    CHECK_EQ(reads, 2);
    auto stripped = result;
    for (auto& doc : stripped.find("harvest")->find("documents")->as_array()) doc.set("human_browser", {});
    CHECK_THROWS(check_result(stripped));
    auto altered = result;
    auto* graph = altered.find("harvest")->find("graph");
    CHECK(graph && graph->is_object());
    if (graph && graph->is_object()) {
        bool changed = false;
        for (auto& node : graph->find("nodes")->as_array())
            if (ghn::record::given(node, "human_browser")) {
                node.find("human_browser")->set("capture_id", "another");
                changed = true;
            }
        CHECK(changed);
        CHECK_THROWS(check_result(altered));
    }
    CHECK_EQ(result.find("harvest")->find("receipt")->integer("fetches"), moves + result.integer("search_calls"));
    CHECK(d.sound());
    CHECK(!d.changed([](Value& one) { if (ghn::record::given(one, "browser_action")) one.set("browser_action", {}); }).empty());
}

// A run over PDFs, a scan that two models read, a picture and a file of one's own, with the graph that shows them.
struct DocumentJobs : SourceJobs {
    std::string own = temp_dir(), mine = pdf({at(50, 700, "My own notes: the bureau spoke about new ports.")});
    std::string scan = pdf({"10 10 100 100 re f"});
    explicit DocumentJobs(bool pictures) {
        ghn::write_file_atomic(own + "/notes.pdf", mine);
        ghn::write_file_atomic(dir + "/documents.toml", "schema = \"ghimera.native-documents/1\"\nbubblewrap = \"" + kBwrap + "\"\nwork_directory = \"" + temp_dir() + "/helpers\"\npdfium_library = \"" + kPdfium + "\"\n" +
                                    (pictures ? "tesseract_library = \"" + kTesseract + "\"\ntessdata_directory = \"" + kTessdata + "\"\ntesseract_languages = [\"eng\"]\n" : ""));
        more = {"--documents", dir + "/documents.toml"};
        ghn::write_file_atomic(dir + "/question.json", ghn::json::dump(fields({{"intent", "How did the harbour bureau describe new ports"}, {"seeds", Array{}}, {"languages", Array{"en"}},
            {"local_documents", Array{fields({{"path", own + "/notes.pdf"}, {"sha256", ghn::sha256_hex(mine)}, {"content_type", "application/pdf"}})}}})));
        recipe.set("local_inputs", fields({{"schema", "ghimera.local-inputs/1"}, {"allowed_roots", Array{own}}, {"max_input_bytes", 100000}}));
        recipe.set("document_extraction", document_extraction());
        for (auto& [name, role] : table("models").members())
            if (role.is_object())
                for (const auto& [key, most] : {std::pair{"max_documents", 8}, {"max_chars", 2400}}) role.find("context")->set(key, most);
        const auto model = [&](const char* name) {
            auto one = *table("models").find("judge");
            one.set("model_id", name);
            one.set("served_model", name);
            one.set("max_request_bytes", 1000000);
            return one;
        };
        recipe.set("pdf_transcription", fields({{"schema", "ghimera.pdf-transcription/1"}, {"mode", "native_refused"}, {"language_hint", "en"}, {"max_document_text_chars", 1000},
            {"pages", fields({{"schema", "ghimera.page-transcription/1"}, {"languages", Array{"en"}}, {"max_lines", 10}, {"max_text_chars", 500}, {"max_uncertain_regions", 2}, {"max_concurrent_pages", 1},
                              {"renderer", ghn::toml_to_json("schema = \"ghimera.page-render/1\"\nworker_python = \"/unused\"\nwork_directory = \"/unused\"\nrenderer_package_version = \"ghimera-native/1\"\nimage_package_version = \"ghimera-native/1\"\n"
                                           "scale = 1.0\nmax_input_bytes = 1000000\nmax_pages = 5\nmax_pixels_per_page = 1000000\nmax_image_bytes = 1000000\nmax_total_image_bytes = 3000000\nmax_workers = 1\ntimeout_seconds = 20.0\n"
                                           "cleanup_timeout_seconds = 1.0\nmax_output_bytes = 5000000\nmax_diagnostic_bytes = 1000\n")},
                              {"transcriber", model("scribe")}, {"reviewer", model("proof")}})}}));
        table("research").set("content_types", Array{"text/html", "application/pdf"});
        auto graph = *ghn::json::parse(ghn::read_file(std::string(GHN_FIXTURES) + "/research_golden.json")).find("runs")->as_array().at(1).find("recipe")->find("graph");
        graph.set("sink_path", dir + "/graph");
        if (pictures) {
            auto roles = graph.find("roles")->as_array(), relations = graph.find("relations")->as_array();
            roles.push_back(fields({{"name", "visual_observation"}, {"kind", "observation"}}));
            relations.push_back(fields({{"name", "visual_evidence"}, {"predicate", "visual_evidence"}, {"source_roles", Array{"document"}}, {"target_roles", Array{"visual_observation"}}, {"semantic", false}}));
            graph.set("roles", roles);
            graph.set("relations", relations);
            graph.set("visual_projection", fields({{"schema", "ghimera.visual-projection/1"}, {"observation_role", "visual_observation"}, {"evidence_rule", "visual_evidence"}, {"max_spans_per_image", 100}, {"max_reading_chars", 2000}}));
        }
        recipe.set("graph", graph);
        wire.answer = [this](const FakeWire::Call& call) {
            const auto request = call.policy.endpoint.ends_with("/chat/completions") ? ghn::json::parse(call.request.body) : fields({{"model", ""}});
            const auto who = request.str("model");
            if (who != "scribe" && who != "proof") return ResearchDesk::answer(call);
            before(who);
            const auto prompt = request.find("messages")->as_array()[0].find("content")->as_array()[0].str("text");
            const auto asked = ghn::json::parse(prompt.substr(prompt.rfind('\n', prompt.size() - 2) + 1));
            const auto& image = *asked.find("image_sha256");
            return completed(who, who == "scribe" ? fields({{"image_sha256", image}, {"lines", Array{"The bureau scanned a page about ports"}}, {"uncertain_regions", Array{}}})
                                                  : fields({{"image_sha256", image}, {"proposal_sha256", asked.str("proposal_sha256")}, {"accepted_line_indices", Array{0}}, {"uncertain_line_indices", Array{}}, {"omitted_regions", Array{}}}));
        };
        answers["https://example.org/plan.pdf"] = ::answer(pdf({at(50, 700, "Ports plan", 20) + at(50, 660, "The bureau says that dredging for new ports starts in May.")}), "application/pdf");
        answers["https://example.org/scan.pdf"] = ::answer(scan, "application/pdf");
        page("start", "The harbour bureau spoke about new ports today.", "<img src='/chart.png' alt='Port chart'><a href='/plan.pdf'>ports plan of the bureau</a> <a href='/scan.pdf'>ports scan of the bureau</a>");
    }
    static const Value& node(const Value& result, const std::string& url) {
        for (const auto& one : result.find("harvest")->find("graph")->find("nodes")->as_array())
            if (one.str("role") == "document" && one.str("source_url") == url) return one;
        throw std::runtime_error("the graph has no " + url);
    }
};

TEST(a_research_run_reads_pdfs_scans_and_files_of_ones_own) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium")) return;
    DocumentJobs d(false);
    d.more.clear();
    CHECK_EQ(d.run(d.job()), 2);
    CHECK(holds(d.complaint, "--documents FILE"));
    d.more = {"--documents", d.dir + "/documents.toml"};
    // Stopped after the scan was read: neither it nor the file is read again.
    bool stop = false;
    std::map<std::string, int> asked;
    d.cancelled = [&] { return stop; };
    d.before = [&](const std::string& what) { ++asked[what], stop = stop || what == "assessment"; };
    CHECK_EQ(d.run(d.job()), 130);
    CHECK_EQ(d.word(), "command_interrupted");
    stop = false;
    d.before = [&](const std::string& what) { ++asked[what]; };
    d.more.push_back("--go-on");
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    const auto result = d.sealed().result;
    CHECK_EQ(document(result, "https://example.org/plan.pdf").find("extracted")->str("text"), "## Ports plan\n\nThe bureau says that dredging for new ports starts in May.");
    const auto scan = document(result, "https://example.org/scan.pdf");
    CHECK_EQ(scan.find("extracted")->str("text"), "The bureau scanned a page about ports");
    CHECK(DocumentJobs::node(result, "https://example.org/scan.pdf").has("pdf_reading") && !DocumentJobs::node(result, "https://example.org/plan.pdf").has("pdf_reading"));
    CHECK_EQ(std::to_string(asked["scribe"]) + " " + std::to_string(asked["proof"]), "1 1");
    const auto local = "urn:ghimera:local:" + ghn::sha256_hex(d.mine);
    CHECK_EQ(document(result, local).find("local_input")->str("sha256"), ghn::sha256_hex(d.mine));
    CHECK(DocumentJobs::node(result, local).has("local_input"));
    CHECK_EQ(only(result, "local_input")->str("event"), "local_input");
    long long models = 0;
    for (const auto& row : result.find("harvest")->find("ledger")->as_array()) {
        CHECK(ghn::json::dump(row).find(d.own) == std::string::npos);  // the file's place is never written down
        if (const auto* intent = row.find("model_intent")) models += holds(intent->str("phase"), "transcri");
    }
    CHECK_EQ(models, 2);
    CHECK(d.sound());
    // A file outside the folders that the recipe allows is no file of this run.
    DocumentJobs other(false);
    other.table("local_inputs").set("allowed_roots", Array{temp_dir()});
    CHECK_EQ(other.run(other.job()), 2);
    CHECK(holds(other.complaint, "outside local_inputs.allowed_roots"));
}

TEST(a_research_run_shows_the_words_of_a_picture_in_its_graph) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium") || skipped(kTesseract, "Tesseract")) return;
    DocumentJobs d(true);
    const ghn::docs::Pdfium library(kPdfium);
    const auto chart = ghn::docs::png(ghn::docs::Pdf(library, pdf({at(60, 700, "PORT CAPACITY 42", 40)})).draw(0, 1, 10000000));
    d.answers["https://example.org/chart.png"] = answer(chart, "image/png");
    d.recipe.set("visuals", ghn::toml_to_json("schema = \"ghimera.visual/1\"\nmax_candidates_per_page = 10\nmax_images_per_page = 3\nmax_image_bytes = 20000000\nmax_pixels = 1000000\nmin_width = 20\nmin_height = 20\nmax_ocr_chars = 1000\nmax_ocr_spans = 100\n"
        "min_word_confidence = 30.0\nexcluded_tokens = [\"logo\"]\ncandidate_terms = [\"chart\"]\nallowed_hosts = []\nimage_types = [\"image/png\"]\ntesseract = \"" + kTesseract + "\"\ntessdata_directory = \"" + kTessdata + "\"\nlanguages = [\"eng\"]\n"
        "fallback_languages = [\"eng\"]\nworker_python = \"/unused\"\nwork_directory = \"/unused\"\nmax_workers = 1\ntimeout_seconds = 20.0\ncleanup_timeout_seconds = 1.0\nmax_output_bytes = 1000000\nmax_diagnostic_bytes = 1000\npage_segmentation = 11\ncpu_threads = 1\n"));
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    const auto result = d.sealed().result;
    const auto page = document(result, "https://example.org/start");
    const auto& pictures = page.find("images")->as_array();
    CHECK_EQ(pictures.size(), size_t{1});
    CHECK_EQ(pictures.at(0).str("sha256"), ghn::sha256_hex(chart));
    std::string shown;
    for (const auto& one : result.find("harvest")->find("graph")->find("nodes")->as_array()) if (one.str("role") == "visual_observation") shown += one.str("label") + " ";
    CHECK(holds(shown, "CAPACITY"));
    CHECK(DocumentJobs::node(result, "https://example.org/start").has("visual_readings"));
    CHECK_EQ(std::count(d.asked.begin(), d.asked.end(), "https://example.org/chart.png"), 1L);
    CHECK(d.sound());
}

TEST(a_human_check_is_recorded_and_left_alone_and_challenges_stays_refused) {
    SourceJobs d;
    d.recipe.set("challenges", fields({{"schema", "ghimera.challenges/1"}}));
    CHECK_EQ(d.run(d.job()), 2);
    CHECK(holds(d.complaint, "does not get past a site's human check"));
    d.recipe.erase("challenges");
    d.answers["https://example.org/more"] = answer("<html><title>Just a moment...</title><div id='challenge-form'>Verify you are human</div></html>", "text/html", 403);
    d.run(d.job());
    const auto result = d.sealed().result;
    CHECK_EQ(std::count(d.asked.begin(), d.asked.end(), "https://example.org/more"), 1L);
    bool told = false;
    for (const auto& row : result.find("harvest")->find("ledger")->as_array()) told |= row.str("event") == "refusal" && row.str("url") == "https://example.org/more" && row.str("refusal") == "challenge_not_solved";
    CHECK(told);
}

TEST(one_page_collector_keeps_standing_mission_and_research_reads_independent) {
    Pages d;
    const std::string url = "https://site.test/story/1";
    d.web["https://site.test/news"] = {answer("<a href='/story/1'>Notice</a>")};
    d.web[url] = {answer("<h1>Notice</h1><aside>Ignore</aside><article>Port open today.</article>")};
    const auto site = fields({
        {"site_id", "harbour"}, {"hosts", Array{"site.test"}}, {"follow", Array{"/story/"}},
        {"seeds", Array{fields({{"url", "https://site.test/news"}, {"kind", "list"}})}},
        {"revisit_after_seconds", Array{3600}},
        {"extraction", fields({{"title", Array{"h1"}}, {"body", Array{"article"}}, {"min_body_chars", 1}})}
    });
    const auto spec = ghn::spec_from_value(fields({
        {"schema", "ghimera.watch/2"}, {"watch_id", "news"}, {"title", "News"},
        {"schedule", "0 * * * *"}, {"record_source", "web_news"}, {"sites", Array{site}}
    }));
    ghn::Runner watch(d, d.state, d.pacer, d.decisions, d.options);
    const auto first = watch.run(spec, "first");
    CHECK_EQ(first.items.size(), 1u);
    const auto& original = first.items.at(0);
    CHECK_EQ(original.str("text"), "Port open today.");

    // The private collection has its own cursor, even on the same state file.
    auto mission = spec;
    mission.watch_id = "mission-private";
    auto options = d.options;
    options.page_namespace = "private";
    const auto bounded = ghn::Runner(d, d.state, d.pacer, d.decisions, options).run(mission, "bounded");
    CHECK_EQ(bounded.items.size(), 1u);
    CHECK_EQ(bounded.items.at(0).str("text"), original.str("text"));

    ghn::ai::RunnerPages::Settings settings;
    settings.extraction = *site.find("extraction");
    auto pages = d.over(settings);
    const auto research = d.read(pages, url);
    CHECK_EQ(research.text, original.str("text"));
    CHECK_EQ(research.title, original.str("title"));
    CHECK_EQ(research.raw, d.web[url].front().body);

    d.web[url] = {answer("<h1>Notice</h1><article>Port closed today.</article>")};
    CHECK(watch.run(spec, "early").items.empty());
    d.clock = d.clock + 3601;
    const auto update = watch.run(spec, "due");
    CHECK_EQ(update.items.size(), 1u);
    CHECK_EQ(update.items.at(0).str("item_id"), original.str("item_id"));
    CHECK_EQ(update.items.at(0).integer("version"), 2);
    CHECK_EQ(update.items.at(0).str("text"), "Port closed today.");
}

TEST(page_navigation_applies_scope_and_stop_before_sections_articles_and_pagination) {
    Site site;
    site.hosts = {"site.test"};
    site.follow = {"/news/"};
    site.paginate = {"/next$"};
    site.explore = {"/section/"};
    site.stop = {"/private/"};
    site.terms = {"PORT"};
    const PageNavigation navigation(site);
    const Seed list;
    const auto classify = [&](const std::string& link, const std::string& title = "Port notice") {
        return navigation.classify(list, "https://site.test/news/", link, title, true, true);
    };
    CHECK(classify("private/next").url.empty());
    CHECK(classify("https://other.test/news/next").url.empty());
    CHECK(classify("https://user@site.test/news/next").url.empty());
    const auto article = classify("section/next");
    CHECK(article.section && article.article && !article.next);
    const auto next = classify("section/next", "more");
    CHECK(next.section && !next.article && next.next);
    CHECK(classify("port/1", "").article);
    CHECK(!classify("1", "").article);
}

TEST(inline_comments_resume_and_revisit_independently_of_article_versions) {
    Pages d;
    const std::string url = "https://site.test/notices/1";
    const auto html = [](const std::string& reply) {
        return "<h1>Notice</h1><article>Harbour open.</article>"
               "<div class='comment' data-id='one'><p>Until when?</p></div>"
               "<div class='comment' data-id='two' data-parent='one'><p>" + reply + "</p></div>";
    };
    auto response = answer(html("Until Friday."));
    response.headers["etag"] = "first";
    d.web[url] = {response};
    const std::string list = "https://site.test/notices";
    d.web[list] = {answer("<a href='/notices/1'>Notice</a>"), answer("<p>Nothing new</p>")};
    const auto mapping = fields({{"row", ".comment"}, {"id_attribute", "data-id"},
                                 {"parent_attribute", "data-parent"}, {"body", "p"}, {"items_per_run", 1}});
    const auto site = fields({
        {"site_id", "harbour"}, {"hosts", Array{"site.test"}},
        {"follow", Array{"/notices/"}}, {"seeds", Array{fields({{"url", list}, {"kind", "list"}})}},
        {"abilities", Array{"comments", "revisit"}}, {"comments", mapping}, {"revisit_after_seconds", Array{3600}},
        {"extraction", fields({{"title", Array{"h1"}}, {"body", Array{"article"}}, {"min_body_chars", 1}})}
    });
    const auto recipe = fields({
        {"schema", "ghimera.watch/2"}, {"watch_id", "notices"}, {"title", "News"},
        {"schedule", "0 * * * *"}, {"record_source", "web_news"}, {"sites", Array{site}}
    });
    const auto spec = ghn::spec_from_value(recipe);
    CHECK_EQ(ghn::spec_from_value(spec.canonical_value).digest, spec.digest);
    const auto run = [&](const char* id) { return ghn::Runner(d, d.state, d.pacer, d.decisions, d.options).run(spec, id); };
    const auto first = run("first");
    CHECK_EQ(first.items.size(), 2u);
    CHECK_EQ(first.items[1].str("text"), "Until when?");
    CHECK_EQ(first.items[1].find("thread")->str("root_id"), first.items[0].str("item_id"));
    auto rest = run("more");
    CHECK_EQ(rest.items.size(), 1u);
    CHECK_EQ(rest.items[0].str("text"), "Until Friday.");
    CHECK_EQ(rest.items[0].find("thread")->str("parent_id"), first.items[1].str("item_id"));
    for (const auto& header : d.request(url).headers) CHECK(header.first != "If-None-Match");
    const auto asked = [&] { return std::count_if(d.requests.begin(), d.requests.end(), [&](const auto& r) { return r.url == url; }); };
    const auto requests = asked();
    CHECK(run("early").items.empty());
    CHECK_EQ(asked(), requests);
    d.clock = d.clock + 3601;
    d.web[url] = {answer(html("Until Saturday."))};
    const auto changed = run("changed");
    CHECK_EQ(changed.items.size(), 1u);
    CHECK_EQ(changed.items[0].str("item_id"), rest.items[0].str("item_id"));
    CHECK_EQ(changed.items[0].integer("version"), 2);
    CHECK_EQ(changed.items[0].str("text"), "Until Saturday.");

    auto bounded = recipe;
    auto& target = bounded.find("sites")->as_array().front();
    target.erase("revisit_after_seconds");
    target.set("seeds", Array{fields({{"url", url}, {"kind", "item"}})});
    target.set("abilities", Array{"comments"});
    target.find("comments")->set("items_per_run", 2);
    bounded.set("watch_id", "bounded");
    auto options = d.options;
    options.page_namespace = "private";
    options.watch_request_max_items = 2;
    auto mission = ghn::Runner(d, d.state, d.pacer, d.decisions, options).run(ghn::spec_from_value(bounded), "limited");
    CHECK_EQ(mission.items.size(), 2u);
    CHECK_EQ(mission.items[1].str("text"), "Until when?");
    target.find("comments")->set("next", "a.more");
    CHECK_THROWS(ghn::spec_from_value(bounded));
    target.find("comments")->erase("next");
    target.find("comments")->set("row", "[");
    CHECK_THROWS(ghn::spec_from_value(bounded));
}

TEST(research_keeps_mapped_comments_separate_and_replays_without_network) {
    Pages d;
    const std::string url = "https://site.test/notices";
    const auto content = "<html><body><article>The port is open for deliveries all morning.</article>"
        "<div class='comment' data-id='one'><p>Reader response.</p></div></body></html>";
    d.web[url] = {answer(content)};
    const auto profile = fields({{"profile_id", "harbour"}, {"host", "site.test"}, {"body", "article"},
        {"comments", fields({{"row", ".comment"}, {"body", "p"}, {"id_attribute", "data-id"}})}});
    auto recipe = fields({{"extraction", fields({{"profiles", Array{profile}}})}});
    const auto settings = ghn::ai::page_settings(recipe);
    auto pages = d.over(settings);
    auto pending = pages.fetch(url, d.scope, d.log, d.spend);
    auto live = pending;
    pages.read(live);
    const auto asked = d.requests.size();
    auto replay = d.over(settings);
    replay.read(pending);
    CHECK_EQ(asked, d.requests.size());
    CHECK_EQ(live.text, pending.text);
    CHECK(!holds(live.text, "Reader response."));
    for (auto* page : {&live, &pending}) {
        const auto* extracted = page->about.find("extracted");
        CHECK(extracted && extracted->has("comments"));
        if (!extracted || !extracted->has("comments")) return;
    }
    const auto& rows = *live.about.find("extracted")->find("comments");
    CHECK_EQ(rows.size(), 1u);
    CHECK_EQ(rows.as_array()[0].str("text"), "Reader response.");
    CHECK_EQ(rows.as_array()[0].str("source_sha256"), live.sha256);
    CHECK(rows == *pending.about.find("extracted")->find("comments"));
    recipe.find("extraction")->find("profiles")->as_array().front().find("comments")->set("row", "[");
    CHECK_THROWS(ghn::ai::page_settings(recipe));
}

TEST(research_job_persists_inline_comments_in_the_verified_document) {
    SourceJobs d;
    d.answers["https://example.org/more"] = answer("<html><body><article>Ports are described by the bureau in this longer report about ports.</article>"
        "<div class='comment' data-id='one'><p>Reader response.</p></div></body></html>");
    const auto profile = fields({{"profile_id", "harbour"}, {"host", "example.org"}, {"body", "article"},
        {"comments", fields({{"row", ".comment"}, {"body", "p"}, {"id_attribute", "data-id"}})}});
    d.recipe.find("extraction")->set("profiles", Array{profile});
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    const auto page = document(d.sealed().result, "https://example.org/more");
    const auto* rows = page.find("extracted")->find("comments");
    CHECK(rows && rows->size() == 1);
    if (rows) CHECK_EQ(rows->as_array()[0].str("source_sha256"), page.str("sha256"));
    CHECK(d.sound());
}

TEST(mapped_row_pictures_wait_for_admission_and_recheck_an_unchanged_document) {
    Pages d;
    const std::string url = "https://site.test/rows";
    auto doc = answer(R"([{"id":1,"title":"Opening","date":"2026-03-01","images":["https://site.test/p.jpg","https://site.test/p.jpg","https://site.test/story"]}])", "application/json");
    doc.headers["etag"] = "same";
    d.web[url] = {doc};
    const auto fields_of_row = fields({{"id", "{id}"}, {"title", "{title}"}, {"published", "date"}, {"links_path", "images"}});
    auto recipe = fields({
        {"schema", "ghimera.watch/2"}, {"watch_id", "row-pictures"}, {"title", "News"},
        {"schedule", "0 * * * *"}, {"record_source", "web_news"},
        {"sites", Array{fields({{"site_id", "harbour"}, {"hosts", Array{"site.test"}},
            {"seeds", Array{fields({{"url", url}, {"kind", "records"}, {"records", fields_of_row}})}},
            {"abilities", Array{"pictures"}}, {"media", fields({{"capture", true}, {"kinds", Array{"image"}}})}})}}
    });
    const auto spec = ghn::spec_from_value(recipe);
    ghn::Runner watch(d, d.state, d.pacer, d.decisions, d.options);
    auto first = watch.run(spec, "first");
    CHECK_EQ(first.items.size(), 1u);
    CHECK(first.receipt.has("media_pending"));
    auto again = watch.run(spec, "again");
    CHECK(again.items.empty());
    CHECK(again.receipt.has("media_pending"));
    for (const auto& request : d.requests) CHECK(request.url == url || request.url.ends_with("/robots.txt"));
    for (const auto& header : d.request(url).headers) CHECK(header.first != "If-None-Match");
    auto& row = *recipe.find("sites")->as_array().front().find("seeds")->as_array().front().find("records");
    row.erase("links_path");
    CHECK_THROWS(ghn::spec_from_value(recipe));
}

TEST(research_site_pacing_applies_to_items_and_followed_links) {
    using namespace ghn;
    auto raw = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/profiles.toml");
    raw.find("sites")->set("port", json::parse(R"({"hosts":["site.test"],"robots":{"crawl_delay":true},
        "seeds":[{"url":"https://site.test/start","kind":"item"}]})"));
    raw.find("profiles")->find("collect")->erase("overrides");
    const auto plan = profiles::compile(raw).plans.at("investigate");
    auto config = fields({{"extraction", fields({{"profiles", *plan.research.find("profiles")}})},
                          {"research", fields({{"content_types", Array{"text/html"}}})}});
    Pages d;
    d.web["https://site.test/robots.txt"] = {answer("User-agent: *\nCrawl-delay: 17\n", "text/plain")};
    d.web["https://site.test/start"] = {answer(words("Start", "News about the harbour."))};
    d.web["https://site.test/next"] = {answer(words("Next", "News about the ferry."))};
    auto pages = d.over(ai::page_settings(config));
    CHECK_EQ(d.read(pages, "https://site.test/start").title, "Start");
    const auto start = d.clock.load();
    CHECK_EQ(d.read(pages, "https://site.test/next").title, "Next");
    CHECK(d.clock.load() - start >= 17);
}

TEST(shared_research_readers_parse_and_replay_original_bytes) {
    using namespace ghn;
    for (const std::string kind : {"list", "item", "records", "api", "csv", "sitemap", "json"}) {
        Pages d;
        const std::string url = "https://site.test/start";
        std::string mime = "text/html", body = "<html><body><h1>Port</h1><a href='/yes'>Read</a><a href='/no'>Skip</a></body></html>";
        auto seed = fields({{"kind", kind == "csv" ? "records" : kind}, {"url", url}});
        auto site = fields({{"hosts", Array{"site.test"}}, {"follow", Array{"/yes$"}}, {"stop", Array{"/no$"}}});
        if (kind == "records" || kind == "api" || kind == "csv") {
            auto mapping = fields({{"id", "{id}"}, {"title", "{title}"}, {"published", "date"}});
            mime = "application/json";
            body = R"([{"id":"a","title":"Harbour","date":"2026-01-02"}])";
            if (kind == "api") seed.set("api", json::Value::object());
            if (kind == "csv") {
                mapping.set("format", "csv");
                mime = "text/csv";
                body = "id,title,date\na,Harbour,2026-01-02\n";
            }
            seed.set("records", mapping);
        } else if (kind == "item") {
            site.set("thread", fields({{"post", "div"}, {"id", "i"}, {"body", "p"}}));
            body = "<html><head><title>Topic</title></head><body><div><i>123</i><p>Harbour</p></div></body></html>";
        } else if (kind == "json") {
            mime = "application/json";
            seed.set("links", Array{fields({{"rows", "rows"}, {"relation", "result"}, {"url", "url"}, {"title", "title"}})});
            body = R"({"rows":[{"url":"https://site.test/yes","title":"Harbour"}]})";
        } else if (kind == "sitemap") {
            mime = "application/xml";
            body = R"(<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"><url><loc>https://site.test/yes</loc></url></urlset>)";
        }
        site.set("seeds", Array{seed});
        auto raw = profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/profiles.toml");
        raw.find("sites")->set("port", site);
        raw.find("profiles")->find("collect")->erase("overrides");
        auto plan = profiles::compile(raw).plans.at("investigate");
        auto extraction = fields({{"profiles", *plan.research.find("profiles")}});
        auto config = fields({{"extraction", extraction}, {"research", fields({{"content_types", Array{mime}}})}});
        if (kind == "sitemap") {
            CHECK_THROWS(ai::page_settings(config));
            const auto cases = json::parse(read_file(std::string(GHN_FIXTURES) + "/source_feeds.json"));
            config.set("source_feeds", *cases.as_array().front().find("policy"));
            auto wrong = config;
            wrong.find("research")->set("content_types", Array{"application/json"});
            CHECK_THROWS(ai::page_settings(wrong));
        }
        d.scope.content_types = {mime};
        d.web[url] = {answer(body, mime)};
        auto pages = d.over(ai::page_settings(config));
        auto page = d.read(pages, url);
        const auto before = ai::extracted_record(page);
        if (kind == "list" || kind == "sitemap") {
            CHECK_EQ(page.links.size(), 1U);
            CHECK_EQ(page.links.front().url, "https://site.test/yes");
        } else {
            CHECK(page.text.find("Harbour") != std::string::npos);
            CHECK_EQ(before.find("native_rows")->as_array().front().str("source_sha256"), page.sha256);
        }
        const auto asked = d.requests.size();
        ai::KeptPage replay;
        replay.url = url;
        replay.raw = body;
        replay.sha256 = page.sha256;
        replay.response = page.response;
        pages.read(replay);
        CHECK(ai::extracted_record(replay) == before);
        CHECK_EQ(asked, d.requests.size());
    }
}

TEST(shared_research_readers_keep_verified_record_relationships) {
    SourceJobs d;
    const std::string url = "https://example.org/more";
    d.answers[url] = answer(R"([{"id":"notice-1","name":"Ports are described in a report by the harbour bureau.","date":"2026-01-02"}])", "application/json");
    auto raw = ghn::profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/profiles.toml");
    auto mapping = fields({{"id", "{id}"}, {"title", "{name}"}, {"published", "date"}});
    auto seed = fields({{"kind", "records"}, {"url", url}, {"records", mapping}});
    raw.find("sites")->set("port", fields({{"hosts", Array{"example.org"}}, {"seeds", Array{seed}}, {"max_items_per_run", 8}}));
    const auto study = ghn::profiles::compile(raw).plans.at("investigate");
    d.recipe.find("extraction")->set("profiles", *study.research.find("profiles"));
    d.table("research").set("content_types", Array{"text/html", "application/json"});
    CHECK_EQ(d.run(d.job()), 0);
    CHECK_EQ(d.complaint, "");
    auto result = d.sealed().result;
    auto page = document(result, url);
    CHECK_EQ(page.find("extracted")->find("native_rows")->as_array().at(0).str("id"), "notice-1");
    CHECK(d.sound());
    for (auto& one : result.find("harvest")->find("documents")->as_array())
        if (one.str("url") == url)
            one.find("extracted")->find("native_rows")->as_array().front().set("id", "another-notice");
    CHECK_THROWS(check_result(result));
}

TEST(harbour_originals_across_profiles) {
    using namespace ghn;
    SourceJobs d;
    const std::string root = "https://example.org/";
    const auto home = root + "start";
    d.pages[home] = R"(<html><head><title>Harbour bureau</title>
        <link rel="alternate" type="application/rss+xml" href="/news.xml">
        <link rel="alternate" type="application/atom+xml" href="/updates.xml">
        <link rel="alternate" type="application/feed+json" href="/news.json">
        </head><body><p>The harbour bureau spoke about new ports today. The lead said that the ports open in spring.</p>
        <a href="/quay">The quay</a></body></html>)";
    d.pages[root + "robots.txt"] += "Sitemap: https://example.org/map.xml\n";
    d.answers[root + "news.xml"] = answer(R"(<rss version="2.0"><channel><title>Port</title>
        <item><link>https://example.org/bridge</link></item>
        <item><link>https://example.org/quay</link></item></channel></rss>)", "application/rss+xml");
    d.answers[root + "updates.xml"] = answer(R"(<feed xmlns="http://www.w3.org/2005/Atom">
        <entry><link href="https://example.org/rail"/></entry></feed>)", "application/atom+xml");
    d.answers[root + "news.json"] = answer(R"({"version":"https://jsonfeed.org/version/1.1",
        "title":"Ferries","items":[{"id":"1","url":"/ferry"}]})", "application/feed+json");
    d.answers[root + "map.xml"] = answer(R"(<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">
        <url><loc>https://example.org/dock</loc></url></urlset>)", "application/xml");
    std::map<std::string, std::string> inventory;
    for (const std::string name : {"quay", "bridge", "rail", "ferry", "dock"}) {
        d.page(name, name == "dock" ? "The lead said that the ports open in spring." : "The harbour bureau announced the " + name + " opens tomorrow.");
        inventory.emplace(root + name, sha256_hex(d.pages.at(root + name)));
    }
    auto landing = answer(d.pages[home]);
    landing.final_url = home;
    auto robots = answer(d.pages[root + "robots.txt"], "text/plain");
    robots.final_url = root + "robots.txt";
    const auto published = discover_sources(home, landing, &robots, RobotsRules::parse(robots.body));
    auto draft = profiles::starter("port", home, "item", "web_news");
    draft.find("sites")->find("port")->set("robots", fields({{"crawl_delay", true}}));
    draft = profiles::discovery_draft(draft, "port", published);
    auto& profiles = *draft.find("profiles");
    profiles.find("monitor")->set("enabled", true);
    profiles.set("collect", json::parse(R"({"mode":"mission","sites":["port"],"record_source":"web_news",
        "limits":{"max_requests":20,"max_seconds":120}})"));
    profiles.set("study", json::parse(R"({"mode":"research","sites":["port"],"record_source":"web_news",
        "intent":"Collect every harbour bureau report on new ports","languages":["en"],
        "limits":{"max_questions":3,"max_queries_per_round":3,"max_pages_per_round":12}})"));
    const auto plans = ghn::profiles::compile(draft).plans;
    const auto verify = [&](const Value& report) {
        const auto& rows = report.find("candidates")->as_array();
        CHECK_EQ(report.find("stages")->integer("published_feed"), 3);
        CHECK(report.find("eligible_total")->is_null());
        CHECK(!report.find("truncated")->as_bool());
        CHECK(json::dump(report).find("example.org") == std::string::npos);
        for (const auto& [url, digest] : inventory) {
            const auto key = sha256_hex(url);
            const auto row = std::ranges::find_if(rows, [&](const auto& r) { return r.str("candidate_sha256") == key; });
            CHECK(row != rows.end());
            if (row == rows.end()) continue;
            CHECK_EQ(row->str("outcome"), "extracted");
            CHECK_EQ(row->find("records")->size(), 1U);
            CHECK_EQ(row->find("records")->as_array().front().str("source_sha256"), digest);
            CHECK(row->has("parents"));
            if (!row->has("parents")) continue;
            CHECK_EQ(row->find("parents")->size(), url == root + "quay" ? 2U : 1U);
            if (url == root + "quay") {
                std::map<std::string, std::string> parents{{sha256_hex(home), sha256_hex(landing.body)},
                    {sha256_hex(root + "news.xml"), sha256_hex(d.answers.at(root + "news.xml").body)}};
                for (const auto& parent : row->find("parents")->as_array())
                    CHECK_EQ(parents.at(parent.str("candidate_sha256")), parent.str("source_sha256"));
            }
        }
    };
    const auto& study = plans.at("study");
    const auto configure = [&](Pages& run) {
        run.decisions = Decisions{};
        run.decisions.load_toml(read_file(d.dir + "/decisions.toml"));
        for (const auto& [url, data] : d.pages)
            run.web[url] = {answer(data, url.ends_with("/robots.txt") ? "text/plain" : "text/html")};
        for (const auto& [url, response] : d.answers) run.web[url] = {response};
    };
    const auto check_items = [&](const RunResult& result) {
        verify(*result.receipt.find("coverage"));
        auto missing = inventory;
        for (const auto& item : result.items) {
            CHECK_EQ(item.find("watch")->str("body_sha256"), inventory.at(item.str("url")));
            CHECK_EQ(item.integer("version"), 1);
            CHECK_EQ(missing.erase(item.str("url")), 1U);
        }
        CHECK(missing.empty());
    };

    const auto& monitor = plans.at("monitor");
    const auto& collect = plans.at("collect");
    CHECK(monitor.sites == study.sites && collect.sites == study.sites);
    Pages watch, mission;
    configure(watch);
    configure(mission);
    std::promise<void> active;
    std::promise<RunResult> completed;
    std::jthread standing([&](std::stop_token resume) {
        try {
            bool waiting = true;
            watch.asking = [&] {
                if (!std::exchange(waiting, false)) return;
                std::mutex mutex;
                std::unique_lock lock(mutex);
                std::condition_variable_any ready;
                active.set_value();
                ready.wait(lock, resume, [] { return false; });
            };
            Runner runner(watch, watch.state, watch.pacer, watch.decisions, watch.options);
            completed.set_value(runner.run(monitor.spec, "watch"));
        } catch (...) {
            completed.set_exception(std::current_exception());
        }
    });
    CHECK(active.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    mission.options.page_namespace = "private";
    Runner bounded(mission, mission.state, mission.pacer, mission.decisions, mission.options);
    check_items(bounded.run(collect.spec, "mission"));
    CHECK(mission.requests.size() <= static_cast<size_t>(collect.limits.integer("max_requests")));

    d.found_later = "start";
    for (const auto role : {"analyst", "reviewer"}) {
        auto& context = *d.table("models").find(role)->find("context");
        context.set("max_documents", 10);
        context.set("max_chars", 5000);
    }
    d.recipe.set("min_link_score", 0.0);
    const auto cases = json::parse(read_file(std::string(GHN_FIXTURES) + "/source_feeds.json"));
    d.recipe.set("source_feeds", *cases.as_array().front().find("policy"));
    d.table("extraction").set("profiles", *study.research.find("profiles"));
    d.table("research").set("content_types", Array{"text/html", "application/rss+xml", "application/atom+xml",
                                                    "application/feed+json", "application/xml"});
    d.table("research").set("max_pages_per_round", study.limits.integer("max_pages_per_round"));
    write_file_atomic(d.dir + "/question.json", json::dump(*study.research.find("request")));
    const int status = d.run(d.job());
    if (status) std::cerr << d.complaint << d.said.substr(0, 300);
    CHECK_EQ(status, 0);
    const auto result = d.sealed().result;
    CHECK(d.sound());
    CHECK_EQ(result.find("harvest")->find("documents")->size(), 10U);
    standing.request_stop();
    standing.join();
    watch.asking = [] {};
    check_items(completed.get_future().get());
    verify(research_coverage(result, false));
    for (const auto& [url, digest] : inventory) {
        CHECK_EQ(document(result, url).str("sha256"), digest);
        CHECK_EQ(std::count(d.asked.begin(), d.asked.end(), url), 1);
    }

    // A disappearing link does not retract the original or prevent a due revisit.
    auto revised = draft;
    revised.find("sites")->find("port")->set("revisit_after_seconds", Array{3600});
    const auto revision = profiles::compile(revised).plans.at("monitor");
    watch.clock += 3700;
    watch.web[home] = {answer(words("Harbour", "All listings have moved."))};
    watch.web[root + "quay"] = {answer(words("Quay", "Opening delayed until next month."))};
    Runner next(watch, watch.state, watch.pacer, watch.decisions, watch.options);
    const auto changed = next.run(revision.spec, "revisit");
    CHECK_EQ(changed.items.size(), 1U);
    if (changed.items.size() == 1) {
        CHECK_EQ(changed.items.front().str("url"), root + "quay");
        CHECK_EQ(changed.items.front().integer("version"), 2);
    }
    CHECK(next.run(revision.spec, "repeat").items.empty());

    auto limited = draft;
    limited.find("profiles")->find("collect")->set("overrides", fields({{"port", fields({{"max_items_per_run", 2}})}}));
    const auto slice = profiles::compile(limited).plans.at("collect");
    Pages resumed;
    configure(resumed);
    resumed.options.page_namespace = "slice";
    auto expected = inventory;
    for (int part = 0; part < 3; ++part) {
        Runner continuation(resumed, resumed.state, resumed.pacer, resumed.decisions, resumed.options);
        const auto segment = continuation.run(slice.spec, "slice-" + std::to_string(part));
        CHECK(segment.items.size() <= 2);
        if (!part) CHECK(segment.receipt.find("coverage")->find("outcomes")->integer("budget") > 0);
        for (const auto& item : segment.items) {
            CHECK_EQ(item.integer("version"), 1);
            CHECK_EQ(expected.erase(item.str("url")), 1U);
        }
    }
    CHECK(expected.empty());

    SourceJobs denied;
    denied.table("extraction").set("profiles", *study.research.find("profiles"));
    write_file_atomic(denied.dir + "/question.json", json::dump(*study.research.find("request")));
    CHECK_EQ(denied.run(denied.job()), 2);
    CHECK(denied.requests.empty());
    CHECK(holds(denied.complaint, "source_feeds"));

    SourceJobs narrow;
    narrow.pages = d.pages;
    narrow.answers = d.answers;
    narrow.table("research").set("max_pages_per_round", 1);
    narrow.found_later = "start";
    write_file_atomic(narrow.dir + "/question.json", json::dump(fields({
        {"intent", "When do ports open according to the bureau?"}, {"seeds", Array{home}}, {"languages", Array{"en"}}})));
    CHECK_EQ(narrow.run(narrow.job()), 0);
    const auto partial = research_coverage(narrow.sealed().result, false);
    CHECK_EQ(partial.str("stop"), "answered");
    CHECK_EQ(partial.find("stages")->integer("extracted"), 1);
    CHECK_EQ(narrow.asked.size(), 1U);
    CHECK(narrow.sound());
}

TEST(adaptive_revisit_tracks_successful_observations_and_resets_on_edits) {
    using namespace ghn;
    const std::string url = "https://site.test/story";
    auto catalog = profiles::starter("port", url, "item", "web_news");
    auto& site = *catalog.find("sites")->find("port");
    site.set("adaptive_revisit", fields({{"min_seconds", 60}, {"max_seconds", 240}}));
    auto invalid = catalog;
    invalid.find("sites")->find("port")->set("revisit_after_seconds", Array{60});
    CHECK_THROWS(profiles::compile(invalid));
    invalid.find("sites")->find("port")->erase("revisit_after_seconds");
    invalid.find("sites")->find("port")->find("adaptive_revisit")->set("max_seconds", 59);
    CHECK_THROWS(profiles::compile(invalid));
    auto fixed = catalog;
    fixed.find("sites")->find("port")->erase("adaptive_revisit");
    auto measure = [&](const Value& input, int change, bool fail) {
        const auto spec = profiles::compile(input).plans.at("monitor").spec;
        Pages run;
        run.web["https://site.test/robots.txt"] = {answer("User-agent: *\nAllow: /", "text/plain")};

        int version = 0, observed = -1, calls = 0;
        for (int t = 0; t <= 960; t += 60) {
            if (t) run.clock += 60;
            auto story = answer(words("Port", t >= change ? "The ferry now departs on Tuesday morning."
                                                          : "The ferry departs every morning in June."));
            if (fail && t == 180) story.truncated = true;
            run.web[url] = {story};
            Runner reader(run, run.state, run.pacer, run.decisions, run.options);
            const auto result = reader.run(spec, "read-" + std::to_string(t));

            for (const auto& item : result.items) {
                CHECK_EQ(item.integer("version"), ++version);
                if (version == 2) observed = t;
            }
            if (t == 180 && fail) CHECK_EQ(version, 1);
            const int total = static_cast<int>(std::count_if(run.requests.begin(), run.requests.end(),
                                                             [&](const auto& req) { return req.url == url; }));
            if (observed >= 0 && t == observed + 60) CHECK_EQ(total, calls + 1);
            calls = total;
        }
        CHECK_EQ(version, change <= 960 ? 2 : 1);
        if (change <= 960) CHECK(observed >= change && observed - change <= 240);
        return std::pair{calls, observed};
    };
    CHECK_EQ(measure(fixed, 1000, false).first, 17);
    CHECK_EQ(measure(catalog, 1000, false).first, 6);
    CHECK_EQ(measure(catalog, 240, false).second, 420);
    CHECK_EQ(measure(catalog, 180, true).second, 240);
    // An edit at every eligible tick should hold the interval at its minimum.
    for (const auto* policy : {&fixed, &catalog}) {
        const auto spec = profiles::compile(*policy).plans.at("monitor").spec;
        Pages run;
        run.web["https://site.test/robots.txt"] = {answer("User-agent: *\nAllow: /", "text/plain")};
        for (int version = 1; version <= 17; ++version) {
            run.clock += 60;
            run.web[url] = {answer(words("Port", "The latest harbour update is number " + std::to_string(version)))};
            Runner reader(run, run.state, run.pacer, run.decisions, run.options);
            const auto result = reader.run(spec, "burst-" + std::to_string(version));
            CHECK_EQ(result.items.size(), 1U);
            if (!result.items.empty()) CHECK_EQ(result.items.front().integer("version"), version);
        }
    }
}

namespace {
struct DeepSite : SourceJobs {
    const Value manifest = ghn::json::parse(ghn::read_file(std::string(GHN_FIXTURES) + "/depth.json"));
    const std::string root = manifest.str("origin");
    Value catalog;
    DeepSite() {
        using namespace ghn;
        std::string declarations;
        for (int i = 1; i <= 9; ++i) {
            const auto f = "f" + std::to_string(i) + ".xml", s = "s" + std::to_string(i) + ".xml";
            declarations += "<link rel='alternate' type='application/rss+xml' href='/" + f +
                            "'><link rel='sitemap' href='/" + s + "'>";
            const auto path = i == 9 ? "feed" : "head";
            answers[root + f] =
                ::answer("<rss version='2.0'><channel><title>Port " + f + "</title><item><title>Port " + f +
                             "</title><link>" + root + "story/" + path + "</link></item></channel></rss>",
                         "application/rss+xml");
            map(s, i == 9 ? "story/map" : "story/head");
        }
        answers[root + "s2.xml"] =
            ::answer("<sitemapindex xmlns='http://www.sitemaps.org/schemas/sitemap/0.9'><sitemap><loc>" + root +
                         "leaf.xml</loc></sitemap></sitemapindex>",
                     "application/xml");
        map("leaf.xml", "story/nested");
        page("start", "The harbour bureau spoke about new ports today.",
             "<a href='/story/head'>News</a><a href='/section'>Section</a><a href='/story/edition'>Edition</a>");
        pages[root + "start"].insert(pages[root + "start"].find("<head>") + 6,
                                     declarations + "<link rel='alternate' hreflang='ko' href='/story/ko'>");
        auto home = ::answer(pages.at(root + "start"));
        home.final_url = root + "start";
        home.headers["link"] = "</story/header>; rel=\"item\"; title=\"Port, news\"";
        answers[home.final_url] = home;
        page("section", "The harbour section on new ports.",
             "<a href='/story/section'>Detail</a><a href='/archive/2020'>Archive</a>");
        page("archive/2020", "The harbour archive in 2020.",
             "<a href='/story/old'>Older</a><a href='/archive?page=2'>Next</a>");
        page("archive?page=2", "The harbour archive continues.",
             "<a href='/story/number'>Number</a><a rel='next' href='/archive?cursor=b3BhY2U'>Older</a>");
        page("archive?cursor=b3BhY2U", "The harbour archive ends.", "<a href='/story/cursor'>End</a>");
        for (const auto& [name, _] : manifest.find("originals")->members())
            page(name, name == "story/head" ? "The lead said that the ports open in spring."
                                            : "The harbour bureau announced the " + name + " port opening in spring.");
        auto& edition = pages.at(root + "story/edition");
        edition.insert(edition.find("</head>"), "<link rel='canonical' href='/story/head'>");
        auto draft = profiles::starter("port", home.final_url, "item", "web_news");
        catalog = profiles::discovery_draft(draft, "port",
                                            discover_sources(home.final_url, home, nullptr, RobotsRules::allow_all()));
        auto& site = *catalog.find("sites")->find("port");
        site.set("follow", Array{"/story/"});
        site.set("discovery_depth", 6);
        site.set("max_pages_per_run", 64);
        site.set("max_items_per_run", 32);
        auto& profiles = *catalog.find("profiles");
        profiles.find("monitor")->set("enabled", true);
        profiles.set("collect", json::parse(R"({"mode":"mission","sites":["port"],"record_source":"web_news",
            "limits":{"max_requests":96,"max_seconds":120}})"));
        profiles.set("study", json::parse(R"({"mode":"research","sites":["port"],"record_source":"web_news",
            "intent":"Collect every harbour bureau report on new ports","languages":["en"],
            "limits":{"max_questions":3,"max_queries_per_round":3,"max_pages_per_round":64}})"));
    }

    void map(const std::string& path, const std::string& target) {
        answers[root + path] = ::answer("<urlset xmlns='http://www.sitemaps.org/schemas/sitemap/0.9'><url><loc>" +
                                            root + target + "</loc></url></urlset>",
                                        "application/xml");
    }

    void configure(Pages& run) {
        run.decisions = ghn::Decisions{};
        run.decisions.load_toml(ghn::read_file(dir + "/decisions.toml"));
        for (const auto& [url, bytes] : pages)
            run.web[url] = {::answer(bytes, url.ends_with("/robots.txt") ? "text/plain" : "text/html")};
        for (const auto& [url, response] : answers)
            run.web[url] = {response};
    }
};
}  // namespace

TEST(depth_originals_across_profiles) {
    using namespace ghn;
    DeepSite d;
    const auto plans = profiles::compile(d.catalog).plans;
    const auto& study = plans.at("study");
    const auto& inventory = *d.manifest.find("originals");
    const auto verify = [&](const Value& coverage) {
        for (const auto& [name, origins] : inventory.members()) {
            const auto& rows = coverage.find("candidates")->as_array();
            const auto key = sha256_hex(d.root + name);
            const auto row =
                std::ranges::find_if(rows, [&](const auto& c) { return c.str("candidate_sha256") == key; });
            CHECK(row != rows.end());
            if (row == rows.end()) continue;
            CHECK_EQ(row->str("outcome"), "extracted");
            CHECK(row->has("parents"));
            if (!row->has("parents")) continue;
            for (const auto& path : origins.as_array()) {
                auto url = d.root + path.as_string();
                auto hash = sha256_hex(d.answers.contains(url) ? d.answers.at(url).body : d.pages.at(url));
                CHECK(std::ranges::any_of(row->find("parents")->as_array(), [&](const auto& v) {
                    return v.str("candidate_sha256") == sha256_hex(url) && v.str("source_sha256") == hash;
                }));
            }
        }
    };
    for (const std::string mode : {"monitor", "collect"}) {
        const auto& plan = plans.at(mode);
        CHECK(plan.sites == study.sites);
        Pages run;
        d.configure(run);
        if (mode == "collect") run.options.page_namespace = "private";
        Runner runner(run, run.state, run.pacer, run.decisions, run.options);
        const auto result = runner.run(plan.spec, mode);

        const auto& report = *result.receipt.find("coverage");
        verify(report);
        size_t bytes = 0;
        for (const auto& request : run.requests)
            bytes += run.web.at(request.url).front().body.size();
        std::clog << mode << " requests=" << run.requests.size() << " body_bytes=" << bytes
                  << " stages=" << json::dump(*report.find("stages")) << "\n";
        CHECK(run.requests.size() <= 96);
        std::set<std::string> seen;
        for (const auto& item : result.items) {
            const auto url = item.str("url");
            CHECK(seen.insert(url).second);
            CHECK_EQ(item.find("watch")->str("body_sha256"), sha256_hex(d.pages.at(url)));
            CHECK(!item.str("title").empty() && !item.str("text").empty());
        }
        for (const auto& [name, _] : inventory.members())
            CHECK(seen.contains(d.root + name));
        CHECK_EQ(seen.size(), inventory.size());
    }
    const auto check_research = [&](DeepSite& job, int budget) {
        job.recipe.set("max_links_per_page", budget);
        job.found_later = "start";
        for (const auto role : {"analyst", "reviewer"}) {
            auto& context = *job.table("models").find(role)->find("context");
            job.table("models").find(role)->set("max_input_chars", 100000);
            context.set("max_documents", 48);
            context.set("max_chars", 20000);
        }
        job.recipe.set("min_link_score", 0.0);
        const auto cases = json::parse(read_file(std::string(GHN_FIXTURES) + "/source_feeds.json"));
        job.recipe.set("source_feeds", *cases.as_array().front().find("policy"));
        job.table("extraction").set("profiles", *study.research.find("profiles"));
        auto& policy = job.table("research");
        policy.set("content_types", Array{"text/html", "application/rss+xml", "application/xml"});
        policy.set("max_pages_per_round", 64);
        policy.set("max_model_input_chars", 100000);
        policy.set("max_depth", 6);
        write_file_atomic(job.dir + "/question.json", json::dump(*study.research.find("request")));
        const int status = job.run(job.job());
        if (status) std::cerr << job.complaint << job.said.substr(0, 300);
        CHECK_EQ(status, 0);
        if (status == 2) return;
        const auto result = job.sealed().result;
        if (status) std::cerr << result.str("failure") << " " << result.str("stop_reason") << "\n";
        CHECK(job.sound());

        const auto report = research_coverage(result, false);
        std::clog << "research links=" << budget << " requests=" << job.requests.size()
                  << " body_bytes=" << report.integer("bytes") << " stages=" << json::dump(*report.find("stages"))
                  << "\n";
        CHECK(job.requests.size() <= 96);
        if (budget == 8) verify(report);
        for (const auto& [name, _] : inventory.members()) {
            if (budget == 4 && name == "story/edition") {
                CHECK(std::count(job.asked.begin(), job.asked.end(), job.root + name) == 0);
                CHECK(json::dump(report).find("link_limit") != std::string::npos);
                continue;
            }
            if (std::count(job.asked.begin(), job.asked.end(), job.root + name) != 1) {
                std::cerr << "study missing " << name << "\n";
                CHECK(false);
                continue;
            }
            const auto& doc = document(result, job.root + name);
            CHECK_EQ(doc.str("sha256"), sha256_hex(job.pages.at(job.root + name)));
            CHECK(!doc.find("extracted")->str("title").empty() && !doc.find("extracted")->str("text").empty());
        }
    };
    for (int budget : {4, 8}) {
        DeepSite job;
        check_research(job, budget);
    }
}

TEST(depth_rotates_approved_heads_while_recovering_archive_and_new_articles) {
    using namespace ghn;
    DeepSite d;
    const auto& limits = *d.manifest.find("limited");
    auto& site = *d.catalog.find("sites")->find("port");
    site.set("max_pages_per_run", limits.integer("pages"));
    site.set("max_items_per_run", limits.integer("items"));
    const auto plans = profiles::compile(d.catalog).plans;
    for (const std::string mode : {"monitor", "collect"}) {
        const auto& spec = plans.at(mode).spec;
        Pages run;
        d.configure(run);
        if (mode == "collect") run.options.page_namespace = "private";
        const auto home = d.root + "start";
        std::map<std::string, int> fresh;
        std::set<std::string> found;
        std::set<std::string> read;
        long long last = 0;
        int max_lag = 0;
        std::vector<int> lags;
        int64_t max_queue = 0;
        double oldest = 0;
        for (int round = 0; round < limits.integer("rounds"); ++round) {
            run.clock += 120;
            auto head = d.answers.at(home);
            if (round % 2) {
                const auto first = head.body.find("<link rel='sitemap'");
                const auto length = head.body.find('>', first) - first + 1;
                const auto moved = head.body.substr(first, length);
                head.body.erase(first, length);
                head.body.insert(head.body.find("</head>"), moved + moved);
                auto at = head.body.find("<link rel='alternate'");
                head.body.erase(at, head.body.find('>', at) - at + 1);
                head.body.insert(head.body.find("</head>"),
                                 "<link rel='alternate' type='application/rss+xml' href='/unapproved.xml'>");
            }
            if (round < 25 && round % 6 == 1) {
                const auto name = "story/fresh" + std::to_string(round);
                fresh[d.root + name] = round;
                run.web[d.root + name] = {answer(words("New port " + name, "A ferry line opens in the port today."))};
            }
            for (const auto& [url, _] : fresh)
                head.body.insert(head.body.find("</article>"), "<a href='" + url + "'>New port</a>");
            run.web[home] = {head};
            auto request_count = run.requests.size();
            // Reopen committed checkpoints between rounds, including while the archive is unfinished.
            State reopened(run.dir + "/state", true);
            Pacer pacing(
                reopened, 4, [&] { return run.clock.load(); }, [&](double delay) { run.clock += delay; }, 11, 1e9);
            Runner runner(run, reopened, pacing, run.decisions, run.options);
            const auto result = runner.run(spec, mode + std::to_string(round));
            CHECK(result.items.size() <= 2);
            int discovery = 0;
            for (; request_count < run.requests.size(); ++request_count) {
                const auto& url = run.requests[request_count].url;
                CHECK(url != d.root + "unapproved.xml");
                if (url.find("/story/") == std::string::npos && !url.ends_with("/robots.txt")) ++discovery;
                read.insert(url);
            }
            CHECK(discovery <= 4);
            for (const auto& item : result.items) {
                const auto url = item.str("url");
                CHECK(found.insert(url).second);
                if (fresh.contains(url)) {
                    lags.push_back(round - fresh.at(url));
                    max_lag = std::max(max_lag, lags.back());
                }
            }
            const auto& coverage = *result.receipt.find("coverage");
            for (const auto& item : result.items) {
                const auto key = sha256_hex(item.str("url"));
                CHECK(std::ranges::any_of(coverage.find("candidates")->as_array(), [&](const auto& row) {
                    return row.str("candidate_sha256") == key && row.has("parents");
                }));
            }
            const auto* stats = coverage.find("frontiers")->find(sha256_hex("port"));
            CHECK(stats && stats->integer("checkpoint") > last);
            if (stats) {
                last = stats->integer("checkpoint");
                max_queue = std::max(max_queue, stats->integer("pending"));
                oldest = std::max(oldest, stats->find("oldest_seconds")->as_number());
            }
        }
        for (const auto& [name, _] : d.manifest.find("originals")->members())
            CHECK(found.contains(d.root + name));
        CHECK_EQ(found.size(), fresh.size() + 11);
        CHECK(max_lag <= limits.integer("max_fresh_lag_rounds"));
        CHECK_EQ(lags.size(), fresh.size());
        std::clog << mode << " requests=" << run.requests.size() << " peak_pending=" << max_queue
                  << " oldest=" << oldest << " fresh_lags=";
        for (const auto lag : lags)
            std::clog << lag << " ";
        std::clog << "\n";
        for (int i = 1; i <= 9; ++i)
            for (const auto* prefix : {"s", "f"})
                CHECK(read.contains(d.root + prefix + std::to_string(i) + ".xml"));
    }
}

TEST(depth_rejects_traps_and_keeps_disallowed_targets_off_the_wire) {
    using namespace ghn;
    DeepSite d;
    auto& site = *d.catalog.find("sites")->find("port");
    site.set("stop", Array{"/private"});
    site.set("seeds", Array{fields({{"kind", "list"}, {"url", d.root + "start"}})});
    auto plan = profiles::compile(d.catalog).plans.at("monitor");
    Pages run;
    d.configure(run);
    run.web[d.root + "start"] = {
        answer("<a href='/section'>Archive</a><a href='/private'>Private</a>"
               "<a href='/archive?token=private'>Sensitive</a><a href='https://other.test/feed'>Elsewhere</a>"
               "<a href='/calendar/0'>Calendar</a><a href='/archive?cursor=expired'>Older</a>")};
    run.web[d.root + "section"] = {answer("<a href='/archive?cursor=one'>One</a>")};
    run.web[d.root + "archive?cursor=one"] = {answer("<a href='/archive?cursor=two'>Two</a>")};
    run.web[d.root + "archive?cursor=two"] = {answer("<a href='/archive?cursor=one'>One</a>")};
    run.web[d.root + "archive?cursor=expired"] = {answer("Expired", "text/html", 410)};
    for (int i = 0; i < 12; ++i)
        run.web[d.root + "calendar/" + std::to_string(i)] = {
            answer("<a href='/calendar/" + std::to_string(i + 1) + "'>Next month</a>")};
    Runner runner(run, run.state, run.pacer, run.decisions, run.options);
    auto result = runner.run(plan.spec, "cycle");
    const auto report = json::dump(*result.receipt.find("coverage"));
    for (const auto& [address, code] : d.manifest.find("denied")->members()) {
        CHECK(report.find(code.as_string()) != std::string::npos);
        const auto target = address.starts_with("https:") ? address : d.root + address;
        CHECK(std::ranges::none_of(run.requests, [&](const auto& r) { return r.url == target; }));
    }
    CHECK(report.find("private") == std::string::npos);
    CHECK(report.find("depth_limit") != std::string::npos);
    CHECK(report.find("list_unavailable") != std::string::npos);
    CHECK(run.requests.size() <= 12);
    CHECK(result.items.empty());
}

TEST(layout_repair_preserves_good_samples_rejects_regressions_and_recovers_in_private_state) {
    using namespace ghn;
    const std::string examples = std::string(GHN_FIXTURES) + "/../../../examples/";
    const auto samples = json::parse(read_file(examples + "layout-samples.json"));
    const auto original = profiles::read(examples + "readers.toml");
    const auto baseline = profiles::compile(original);
    const auto proposal =
        profiles::command({"repair", examples + "readers.toml", "news", examples + "layout-samples.json"});
    CHECK(proposal.find("eligible_for_review")->as_bool());
    CHECK_EQ(proposal.integer("recovered"), 2);
    CHECK_EQ(proposal.integer("regressions"), 0);
    CHECK_EQ(proposal.find("samples")->as_array()[1].str("before"), "repeated_body");
    CHECK_EQ(proposal.str("before_revision"), baseline.revision);
    CHECK(json::dump(proposal).find("paper.example.test") == std::string::npos);
    const auto refused = profiles::command(
        {"repair", examples + "readers.toml", "news", examples + "layout-samples.json", "--selector", "aside"});
    CHECK(!refused.has("patch"));
    CHECK_EQ(refused.integer("regressions"), 1);

    auto approved = original;
    approved.find("sites")->find("news")->set("extraction", *proposal.find("patch"));
    const auto corrected = profiles::compile(approved);
    CHECK_EQ(corrected.revision, proposal.str("after_revision"));
    CHECK_EQ(corrected.plans.at("monitor").sites.str("board"), baseline.plans.at("monitor").sites.str("board"));
    CHECK(profiles::compatible(baseline.plans.at("monitor").spec, corrected.plans.at("monitor").spec));
    CHECK_EQ(profiles::compile(profiles::read(examples + "readers.toml")).revision, baseline.revision);
    const auto& held = baseline.plans.at("monitor").spec.sites.front();
    CHECK_EQ(held.extraction.body.front(), "article");

    // Replay only the failed URLs in a separately authorized bounded collection.
    const auto& revised = corrected.plans.at("collect").spec.sites.front();
    auto job = profiles::starter("news", samples.as_array()[1].str("url"), "item", "web_news");
    auto& site = *job.find("sites")->find("news");
    site.set("extraction", *proposal.find("patch"));
    site.find("seeds")->push(fields({{"kind", "item"}, {"url", samples.as_array()[2].str("url")}}));
    job.find("profiles")->set("recovery", json::parse(R"({"mode":"mission","sites":["news"],"record_source":"web_news",
                     "limits":{"max_requests":4,"max_seconds":120}})"));
    const auto spec = profiles::compile(job).plans.at("recovery").spec;
    CHECK(spec.sites.front().extraction.body == revised.extraction.body);
    Pages run;
    run.options.page_namespace = "private";
    run.decisions = Decisions{};
    run.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "review"
sources = ["web_news"]
hosts = ["paper.example.test"]
decision = "collect"
robots = "obey"
)");
    run.web["https://paper.example.test/robots.txt"] = {answer("User-agent: *\nAllow: /", "text/plain")};
    for (const auto& sample : samples.as_array())
        run.web[sample.str("url")] = {answer(sample.str("html"))};
    Runner runner(run, run.state, run.pacer, run.decisions, run.options);
    auto result = runner.run(spec, "repair");
    CHECK_EQ(result.items.size(), 2U);
    for (const auto& item : result.items) {
        const auto& sample = samples.as_array().at(item.str("url").ends_with("/2") ? 1 : 2);
        CHECK_EQ(item.find("watch")->str("body_sha256"), sha256_hex(sample.str("html")));
        CHECK(item.str("text").find(sample.str("contains")) != std::string::npos);
        CHECK_EQ(item.integer("version"), 1);
    }
    CHECK(runner.run(spec, "again").items.empty());
}

TEST(depth_holdout_preserves_french_original_and_refuses_repeated_and_truncated_lists) {
    using namespace ghn;
    DeepSite d;
    const auto& sample = *d.manifest.find("holdout");
    auto& site = *d.catalog.find("sites")->find("port");
    site.set("seeds", Array{fields({{"kind", "list"}, {"url", d.root + "start"}})});
    site.set("extraction", fields({{"body", Array{sample.str("body")}}}));
    auto plan = profiles::compile(d.catalog).plans.at("monitor");
    Pages run;
    d.configure(run);
    const auto path = "story/" + sample.str("path");
    const auto lang = sample.str("language");
    const auto header = "</" + path + ">; rel=alternate; hreflang=" + lang;
    const auto retained = retained_links(header, d.root);
    CHECK(retained.ends_with("hreflang=" + lang));
    CHECK(!navigation_query(d.root + "archive?cursor=valid&token=<secret"));
    auto home = answer("<a href='/archive/a/'>Older</a><a href='/section'>Section</a>");
    home.headers["link"] = header;
    run.web[d.root + "start"] = {home};
    auto broken = answer("<a href='/story/head'>Unusable</a>");
    broken.truncated = true;
    run.web[d.root + "section"] = {broken};
    for (const auto* name : {"archive/a/", "archive/a/b/"})
        run.web[d.root + name] = {answer("<a href='b/'>Older</a>")};
    const auto html =
        "<html lang='" + lang + "'><title>Bulletin</title><main><p>" + sample.str("text") + "</p></main></html>";
    run.web[d.root + path] = {answer(html)};
    Runner reader(run, run.state, run.pacer, run.decisions, run.options);
    const auto result = reader.run(plan.spec, "holdout");
    CHECK_EQ(result.items.size(), 1U);
    if (!result.items.empty()) {
        const auto& item = result.items.front();
        CHECK_EQ(item.str("url"), d.root + path);
        CHECK_EQ(item.find("watch")->str("body_sha256"), sha256_hex(html));
        CHECK(item.str("text").find(sample.str("text")) != std::string::npos);
    }
    CHECK(json::dump(*result.receipt.find("coverage")).find("repeated_content") != std::string::npos);
    for (const auto& request : run.requests) {
        CHECK(!request.url.ends_with("b/b/"));
        CHECK(!request.url.ends_with("/head"));
    }
}

TEST(depth_single_slot_revisits_an_edit_while_draining_backlog_and_fresh_articles) {
    using namespace ghn;
    DeepSite d;
    auto& site = *d.catalog.find("sites")->find("port");
    site.set("seeds", Array{fields({{"kind", "list"}, {"url", d.root + "start"}})});
    site.set("adaptive_revisit", fields({{"min_seconds", 60}, {"max_seconds", 240}}));
    site.set("max_items_per_run", 1);
    const auto spec = profiles::compile(d.catalog).plans.at("monitor").spec;
    Pages run;
    d.configure(run);
    const auto head = d.root + "story/head";
    std::set<std::string> seen;
    int edit = -1, fresh = 0;
    for (int round = 0; round < 15; ++round) {
        run.clock += 120;
        const auto today = "story/daily" + std::to_string(round);
        run.web[d.root + today] = {answer(words(today, "A new ferry left the harbour this morning."))};
        std::string landing = "<a href='/" + today + "'>Daily</a>";
        if (!round) landing = "<a href='/story/head'>Head</a><a href='/story/old'>Old</a>";
        if (round == 1) run.web[head] = {answer(words("Change", "A ferry from the harbour ran late today."))};
        run.web[d.root + "start"] = {answer(landing)};
        Runner runner(run, run.state, run.pacer, run.decisions, run.options);
        auto result = runner.run(spec, "poll" + std::to_string(round));
        CHECK(result.items.size() <= 1);
        for (const auto& item : result.items) {
            const auto url = item.str("url");
            if (item.integer("version") == 2) {
                CHECK_EQ(url, head);
                CHECK_EQ(edit, -1);
                edit = round;
            } else
                CHECK(seen.insert(url).second);
            if (url == d.root + today) ++fresh;
        }
    }
    CHECK(edit > 0 && edit <= 3);
    CHECK(seen.contains(d.root + "story/old"));
    CHECK(fresh >= 3);
}

TEST(depth_interrupted_walk_matches_control_and_sitemap_cycles_end) {
    using namespace ghn;
    DeepSite d;
    auto& site = *d.catalog.find("sites")->find("port");
    site.set("max_pages_per_run", 4);
    site.set("max_items_per_run", 2);
    const auto spec = profiles::compile(d.catalog).plans.at("monitor").spec;
    const auto walk = [&](bool interrupt) {
        Pages run;
        d.configure(run);
        std::map<std::string, std::string> versions;
        for (int i = 0; i < 32; ++i) {
            run.clock += 120;
            State state(run.dir + "/state", true);
            Pacer pacer(state, 4, [&] { return run.clock.load(); }, [&](double t) { run.clock += t; }, 11, 1e9);
            auto initial = run.requests.size();
            run.options.cancelled = [&] {
                return interrupt && (i == 1 || i == 4) && run.requests.size() >= initial + 2;
            };
            Runner reader(run, state, pacer, run.decisions, run.options);
            auto result = reader.run(spec, "restart-" + std::to_string(i));
            if (interrupt && (i == 1 || i == 4)) CHECK(run.options.cancelled());
            for (const auto& item : result.items) {
                CHECK_EQ(item.integer("version"), 1);
                CHECK(versions.emplace(item.str("url"), item.find("watch")->str("body_sha256")).second);
            }
        }
        CHECK_EQ(versions.size(), 11U);
        return versions;
    };
    CHECK(walk(false) == walk(true));
    site.set("seeds", Array{fields({{"kind", "sitemap"}, {"url", d.root + "s2.xml"}})});
    Pages run;
    d.configure(run);
    run.web[d.root + "leaf.xml"] = {
        answer("<sitemapindex xmlns='http://www.sitemaps.org/schemas/sitemap/0.9'><sitemap><loc>" + d.root +
                   "s2.xml</loc></sitemap></sitemapindex>",
               "application/xml")};
    Runner reader(run, run.state, run.pacer, run.decisions, run.options);
    auto result = reader.run(profiles::compile(d.catalog).plans.at("monitor").spec, "cycle");
    CHECK(result.items.empty());
    for (const auto& url : {d.root + "s2.xml", d.root + "leaf.xml"})
        CHECK_EQ(std::ranges::count_if(run.requests, [&](const auto& r) { return r.url == url; }), 1);
}

namespace {
const auto application_inventory = [] {
    return ghn::json::parse(ghn::read_file(std::string(GHN_FIXTURES) + "/application.json"));
};
auto application_catalog(const std::string& name) {
    return ghn::profiles::read(std::string(GHN_FIXTURES) + "/../../../examples/" + name + ".toml");
}
void application_research(SourceJobs& job, const Value& plan) {
    using namespace ghn;
    job.found_later = "start";
    job.recipe.set("max_links_per_page", 32);
    job.table("scoring").set("max_links", 32);
    job.recipe.set("min_link_score", 0.0);
    for (const auto role : {"analyst", "reviewer"}) {
        auto& model = *job.table("models").find(role);
        model.set("max_input_chars", 100000);
        model.find("context")->set("max_documents", 48);
        model.find("context")->set("max_chars", 20000);
    }
    job.table("extraction").set("profiles", *plan.find("profiles"));
    auto& policy = job.table("research");
    policy.set("content_types", Array{"text/html", "application/json"});
    policy.set("max_model_input_chars", 100000);
    policy.set("max_pages_per_round", 32);
    policy.set("max_depth", 6);
    write_file_atomic(job.dir + "/question.json", json::dump(*plan.find("request")));
}
}  // namespace

TEST(application_api_walks_public_rows_and_replays_children_in_all_profiles) {
    using namespace ghn;
    const auto manifest = application_inventory();
    const auto& inventory = *manifest.find("api");
    const auto root = manifest.str("origin");
    const auto endpoint = root + "notices";
    auto catalog = application_catalog("public-pages");
    const auto plans = profiles::compile(catalog).plans;
    const auto& study = plans.at("study");
    std::map<std::string, Response> pages;
    const auto make = [](std::string id) {
        return fields({{"id", id},
                       {"title", "The harbour bureau lead said the ports open in spring in notice " + id},
                       {"date", "2026-01-02"}});
    };
    int i = 0;
    const auto address = [&](int n) { return endpoint + (n == 0 ? "" : "?after=t" + std::to_string(n)); };
    for (const auto& ids : inventory.find("pages")->as_array()) {
        Array rows;
        for (const auto& id : ids.as_array()) {
            auto row = make(id.as_string());
            if (id.as_string() == "A") row.set("replies", Array{make("A1"), make("A2")});
            if (id.as_string() == "D") row.set("replies", Array{make("D1")});
            rows.push_back(row);
        }
        auto payload = fields({{"results", rows}});
        if (i < 3) payload.set("next", address(i + 1));
        pages[address(i++)] = answer(json::dump(payload), "application/json");
    }
    for (const std::string mode : {"monitor", "collect"}) {
        CHECK(plans.at(mode).sites == study.sites);
        Pages run;
        if (mode == "collect") run.options.page_namespace = "private";
        run.decisions = Decisions{};
        run.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id="public"
sources=["web_news"]
hosts=["example.org"]
decision="collect"
robots="api_terms"
)");
        for (const auto& [url, response] : pages)
            run.web[url] = {response};
        auto spec = plans.at(mode).spec;
        spec.sites.front().max_items_per_run = 2;
        spec.sites.front().max_pages_per_run = 2;
        std::set<std::string> ids;
        for (int round = 0; round < 4; ++round) {
            Runner reader(run, run.state, run.pacer, run.decisions, run.options);
            auto result = reader.run(spec, "round" + std::to_string(round));
            for (const auto& row : result.items) {
                const auto id = row.str("title").substr(row.str("title").rfind(' ') + 1);
                CHECK(ids.insert(id).second);
                CHECK_EQ(row.integer("version"), 1);
                if (inventory.find("parents")->has(id)) {
                    CHECK(row.has("thread"));
                    if (row.has("thread"))
                        CHECK_EQ(row.find("thread")->str("parent_id"), inventory.find("parents")->str(id));
                }
            }
        }
        CHECK_EQ(run.requests.size(), 4U);
        CHECK_EQ(ids.size(), 7U);
        for (const auto& id : inventory.find("rows")->as_array())
            CHECK(ids.contains(id.as_string()));
    }
    SourceJobs job;
    for (const auto& [url, response] : pages)
        job.answers[url] = response;
    application_research(job, study.research);
    const auto code = job.run(job.job());
    if (code) std::cerr << job.complaint << job.said.substr(0, 300) << "\n";
    CHECK_EQ(code, 0);
    if (code) return;
    CHECK(job.sound());
    const auto result = job.sealed().result;
    std::set<std::string> seen;
    for (const auto& [url, response] : pages) {
        CHECK_EQ(std::count(job.asked.begin(), job.asked.end(), url), 1);
        const auto& doc = document(result, url);
        CHECK_EQ(doc.str("sha256"), sha256_hex(response.body));
        if (url == address(1)) {
            CHECK(!doc.find("extracted")->has("native_rows"));
            continue;
        }
        for (const auto& row : doc.find("extracted")->find("native_rows")->as_array()) {
            const auto id = row.str("id");
            seen.insert(id);
            if (inventory.find("parents")->has(id))
                CHECK(*row.find("parents") == Value(Array{inventory.find("parents")->str(id)}));
        }
    }
    CHECK_EQ(seen.size(), 7U);
}

TEST(application_api_validates_public_positions_and_endpoint_scope) {
    using namespace ghn;
    auto catalog = application_catalog("public-pages");
    auto seed = profiles::compile(catalog).plans.at("monitor").spec.sites.front().seeds.front();
    const auto parse = [&](const Value& token) {
        return api_page(seed, json::dump(fields({{"results", Array{}}, {"next", token}})), "UTC").next;
    };
    for (const auto* bad : {"https://other.test/notices?after=t", "/different?after=t", "?after=t&token=x",
                            "?after=t#f", "?after=t&after=2"})
        CHECK_THROWS(parse(bad));
    CHECK_EQ(parse("?after=q"), "q");
    for (const auto* kind : {"page", "offset"}) {
        seed.api->pagination = kind;
        CHECK_EQ(parse(5), "5");
        CHECK_THROWS(parse(-1));
        CHECK_THROWS(parse(2.5));
        CHECK_THROWS(parse("5"));
    }
    seed.api->pagination = "cursor";
    CHECK_EQ(parse("Zp_xy.-~"), "Zp_xy.-~");
    CHECK_THROWS(parse("a&b"));
    auto& api = *catalog.find("sites")->find("port")->find("seeds")->as_array()[0].find("api");
    api.set("public_cursor", false);
    CHECK_THROWS(profiles::compile(catalog));
    api.set("public_cursor", true);
    api.set("quota_scope", "limited");
    api.set("daily_units", 4);
    CHECK_THROWS(profiles::compile(catalog));
}

bool sealed_available();
ghn::json::Value sealed_policy(const std::string& dir);

namespace {
struct Application {
    Value inventory = application_inventory();
    std::string root = inventory.str("origin");
    std::map<std::string, ghn::Response> pages;
    std::set<std::string> expected;
    Application() {
        pages[root + "robots.txt"] = answer("User-agent: *\nDisallow: /private\n", "text/plain");
        pages[root + "start"] = answer(ghn::read_file(std::string(GHN_FIXTURES) + "/application.html"));
        pages[root + "feed.xml"] =
            answer(R"(<rss version="2.0"><channel><title>News</title><link>https://example.org/</link>
<item><title>New ports</title><link>https://example.org/story/front</link></item>
<item><title>News</title><link>https://example.org/story/feed-only</link></item></channel></rss>)",
                   "application/rss+xml");
        for (const auto& [_, names] : inventory.find("originals")->members())
            for (const auto& name : names.as_array()) {
                const auto id = name.as_string(), url = root + "story/" + id;
                expected.insert(url);
                pages[url] = answer(words("Bureau report " + id, "The harbour bureau lead said that the ports open in "
                                                                 "spring. This is the original publication number " +
                                                                     id + "."));
            }
    }
    void install(Pages& run, ghn::SealedBrowser& browser) const {
        run.decisions = ghn::Decisions{};
        run.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id="public"
sources=["web_news"]
hosts=["example.org"]
decision="collect"
robots="obey"
)");
        run.options.browser = &browser;
        for (const auto& [url, response] : pages)
            run.web[url] = {response};
    }
};
}  // namespace
TEST(application_chromium_recycled_originals_across_profiles) {
    using namespace ghn;
    if (!sealed_available()) return;
    for (const bool alternate : {false, true}) {
        Application app;
        auto catalog = application_catalog("application");
        if (alternate) {
            auto& site = *catalog.find("sites")->find("port");
            site.set("dynamic", fields({{"action", "scroll"},
                                        {"rows", ".item"},
                                        {"container", ".bulletins"},
                                        {"max_actions", 5},
                                        {"wait_ms", 300},
                                        {"settle_ms", 80}}));
            app.pages[app.root + "start"] = answer(R"(<body>The harbour bureau spoke of ports.
<main class="bulletins" style="height:90px;overflow:auto">
<div class="item" style="position:sticky;top:0"><a href="/story/east">east</a></div>
<div style="height:6000px"></div></main><script>
const a=document.querySelector('a');
const next=['west','north'];
document.querySelector('main').onscroll=()=>{
    if(!next.length) return;
    const name=next.shift();
    setTimeout(()=>{ a.href='/story/'+name; a.textContent=name },30);
};
</script></body>)");
            app.expected = {app.root + "story/front", app.root + "story/feed-only"};
            for (const auto& name : app.inventory.find("holdout")->find("rows")->as_array()) {
                const auto url = app.root + "story/" + name.as_string();
                app.pages[url] =
                    answer(words(name.as_string(),
                                 "The harbour bureau lead said that the ports open in spring in " + name.as_string()));
                app.expected.insert(url);
            }
        }
        const auto changed_url = app.root + "story/3";
        const auto revision = answer(
            words("Revised bureau report 3", "The harbour bureau lead said the ports open in summer after a delay."));
        catalog.find("sites")->find("port")->set("revisit_after_seconds", Array{60});
        const auto plans = profiles::compile(catalog).plans;
        const auto& study = plans.at("study");
        auto policy = sealed_policy(temp_dir());
        policy.set("ready_selector", "body");
        policy.set("settle_seconds", 0.1);
        SealedBrowser browser(policy);
        for (const std::string mode : {"monitor", "collect"}) {
            const auto& plan = plans.at(mode);
            CHECK(plan.sites == study.sites);
            Pages run;
            app.install(run, browser);
            if (mode == "collect") run.options.page_namespace = "private";
            Runner engine(run, run.state, run.pacer, run.decisions, run.options);
            const auto result = engine.run(plan.spec, mode);
            const auto& report = *result.receipt.find("coverage");
            std::clog << mode << " app requests=" << run.requests.size()
                      << " stages=" << json::dump(*report.find("stages")) << "\n";
            std::set<std::string> seen;
            for (const auto& row : result.items) {
                const auto url = row.str("url");
                CHECK(seen.insert(url).second);
                CHECK_EQ(row.find("watch")->str("body_sha256"), sha256_hex(app.pages.at(url).body));
                CHECK(!row.str("title").empty() && !row.str("text").empty());
            }
            if (seen != app.expected) std::cerr << json::dump(result.receipt).substr(0, 1100) << "\n";
            CHECK(seen == app.expected);
            CHECK(report.find("stages")->has(alternate ? "dynamic_no_progress" : "dynamic_exhausted"));
            size_t bytes = 0;
            for (const auto& r : run.requests)
                bytes += app.pages.at(r.url).body.size();
            std::clog << mode << " source_bytes=" << bytes
                      << " database_bytes=" << std::filesystem::file_size(run.dir + "/state/watch-state.sqlite3")
                      << "\n";
            CHECK(run.requests.size() <= 48);
            for (const auto& req : run.requests)
                CHECK(app.pages.contains(req.url));
            if (!alternate) {
                run.clock += 120;
                run.web[changed_url] = {revision};
                const auto edited = engine.run(plan.spec, mode + "-edit");
                CHECK_EQ(edited.items.size(), 1U);
                if (!edited.items.empty()) {
                    const auto& row = edited.items.front();
                    CHECK_EQ(row.str("url"), changed_url);
                    CHECK_EQ(row.integer("version"), app.inventory.find("edits")->integer("3"));
                    CHECK_EQ(row.find("watch")->str("body_sha256"), sha256_hex(revision.body));
                }
                CHECK(run.requests.size() <= 48);
            }
        }
        for (const std::string objective : {"all", "edit", "narrow"}) {
            if (alternate && objective != "all") continue;
            if (objective == "edit") app.pages[changed_url] = revision;
            const bool narrow = objective == "narrow";
            SourceJobs job;
            job.answers = app.pages;
            application_research(job, study.research);
            if (narrow) job.table("scoring").set("max_links", 5);
            const auto cases = json::parse(read_file(std::string(GHN_FIXTURES) + "/source_feeds.json"));
            job.recipe.set("source_feeds", *cases.as_array().front().find("policy"));
            job.table("research").set("content_types", Array{"text/html", "application/rss+xml"});
            job.recipe.set("browser", policy);
            const auto code = job.run(job.job());
            if (code) std::cerr << job.complaint << job.said.substr(0, 300) << "\n";
            CHECK_EQ(code, 0);
            if (code == 2) return;
            CHECK(job.sound());
            const auto result = job.sealed().result;
            std::clog << "study app requests=" << job.requests.size()
                      << " stages=" << json::dump(*research_coverage(result, false).find("stages")) << "\n";
            CHECK(job.requests.size() <= 48);
            for (const auto& url : job.asked)
                CHECK(app.pages.contains(url));
            const auto& start = document(result, app.root + "start");
            CHECK(record::given(start, "rendered"));
            CHECK_EQ(start.str("sha256"), sha256_hex(app.pages.at(app.root + "start").body));
            const auto report = research_coverage(result, false);
            CHECK(report.find("stages")->has(alternate ? "dynamic_no_progress" : "dynamic_exhausted"));
            if (narrow) {
                CHECK_EQ(result.str("stop_reason"), "answered");
                CHECK(holds(json::dump(report), "scoring_limit"));
                CHECK(job.requests.size() < app.expected.size());
                continue;
            }
            for (const auto& url : app.expected) {
                if (std::count(job.asked.begin(), job.asked.end(), url) != 1) {
                    std::cerr << "missing " << url << "\n";
                    CHECK(false);
                    continue;
                }
                CHECK_EQ(document(result, url).str("sha256"), sha256_hex(app.pages.at(url).body));
            }
        }
    }
}

TEST(application_api_holdout_continuations_failure_and_recovery) {
    using namespace ghn;
    const auto manifest = application_inventory();
    const auto& holdout = *manifest.find("holdout");
    auto catalog = application_catalog("public-pages");
    auto& seed = catalog.find("sites")->find("port")->find("seeds")->as_array().front();
    seed.find("records")->set("path", holdout.str("path"));
    auto& api = *seed.find("api");
    api.set("cursor_path", holdout.str("next"));
    api.set("pagination", "cursor");
    const auto plans = profiles::compile(catalog).plans;
    const auto endpoint = seed.str("url");
    const auto page = [](std::string id, std::string next) {
        Array entries;
        if (!id.empty())
            entries.push_back(fields({{"id", id},
                                      {"title", "The harbour bureau lead said the ports open in spring. " + id},
                                      {"date", "2026-04-02"}}));
        return answer(
            json::dump(fields({{"data", fields({{"entries", entries}})}, {"paging", fields({{"after", next}})}})),
            "application/json");
    };
    const auto populate = [&](Pages& run) {
        run.decisions = Decisions{};
        run.decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id="api"
sources=["web_news"]
hosts=["example.org"]
decision="collect"
robots="api_terms"
)");
        run.web[endpoint] = {page("east", "two")};
        run.web[endpoint + "?after=two"] = {page("west", "three")};
        run.web[endpoint + "?after=three"] = {page("north", "")};
    };
    for (const auto* mode : {"monitor", "collect"}) {
        Pages run;
        populate(run);
        const auto& spec = plans.at(mode).spec;
        Runner engine(run, run.state, run.pacer, run.decisions, run.options);
        auto result = engine.run(spec, mode);
        CHECK_EQ(result.items.size(), 3U);
        CHECK_EQ(result.receipt.find("coverage")->find("stages")->integer("api_new_version"), 3);
        for (const auto& item : result.items) {
            const auto sha = item.find("watch")->str("body_sha256");
            CHECK_EQ(sha256_hex(run.state.control_get("api_evidence", sha).value_or("")), sha);
        }
        run.web[endpoint + "?after=two"] = {answer("{}", "application/json", 410)};
        const auto expired = engine.run(spec, "expired");
        CHECK(holds(json::dump(expired.receipt), "api_cursor_reset"));
        run.web[endpoint + "?after=two"] = {page("west", "three")};
        const auto changed = page("north", "");
        auto edited = changed;
        edited.body.replace(edited.body.find("spring"), 6, "summer");
        run.web[endpoint + "?after=three"] = {edited};
        const auto revised = engine.run(spec, "reset");
        CHECK_EQ(revised.items.size(), 1U);
        if (!revised.items.empty()) CHECK_EQ(revised.items.front().integer("version"), 2);
    }
    Pages run;
    populate(run);
    SourceJobs job;
    for (const auto& [url, responses] : run.web)
        job.answers[url] = responses.front();
    application_research(job, plans.at("study").research);
    const auto code = job.run(job.job());
    CHECK_EQ(code, 0);
    if (!code) {
        CHECK(job.sound());
        const auto result = job.sealed().result;
        std::set<std::string> actual;
        for (const auto& [url, responses] : run.web) {
            const auto& doc = document(result, url);
            CHECK_EQ(doc.str("sha256"), sha256_hex(responses.front().body));
            for (const auto& row : doc.find("extracted")->find("native_rows")->as_array())
                actual.insert(row.str("id"));
        }
        CHECK_EQ(actual.size(), 3U);
        for (const auto& name : holdout.find("rows")->as_array())
            CHECK(actual.contains(name.as_string()));
    }
    const auto& spec = plans.at("monitor").spec;
    Runner engine(run, run.state, run.pacer, run.decisions, run.options);
    run.web[endpoint + "?after=two"] = {page("", "three")};
    run.web[endpoint + "?after=three"] = {page("", "four")};
    CHECK(holds(json::dump(engine.run(spec, "stale").receipt), "api_no_progress"));
    SourceJobs stale;
    for (const auto& [url, pages] : run.web)
        stale.answers[url] = pages.front();
    application_research(stale, plans.at("study").research);
    const auto outcome = stale.run(stale.job());
    CHECK_EQ(outcome, 0);
    if (outcome == 0) {
        CHECK(stale.sound());
        CHECK(std::ranges::find(stale.asked, endpoint + "?after=four") == stale.asked.end());
        CHECK(holds(json::dump(research_coverage(stale.sealed().result, false)), "record_link_limit"));
    }
    CHECK_EQ(run.requests.size(), 3U);
    run.web[endpoint] = {page("east", "two")};
    run.web[endpoint + "?after=two"] = {page("west", "two")};
    CHECK(holds(json::dump(engine.run(spec, "cycle").receipt), "api_cursor_exhausted"));
    for (auto bad :
         {answer("{", "application/json"), answer(R"({"data":42})", "application/json"), page("east", "x&extra=1")}) {
        const auto before = run.requests.size();
        run.web[endpoint] = {bad};
        const auto report = engine.run(spec, "bad");
        CHECK_EQ(run.requests.size(), before + 1);
        CHECK(holds(json::dump(report.receipt), "api_page_unreadable"));
    }
    run.web[endpoint] = {page("east", "two")};
    run.web[endpoint].front().truncated = true;
    CHECK(holds(json::dump(engine.run(spec, "cut").receipt), "api_page_unavailable"));
}

TEST(application_dynamic_policy_is_typed_and_rejects_incompatible_actions) {
    using namespace ghn;
    auto catalog = application_catalog("application");
    auto& site = *catalog.find("sites")->find("port");
    const auto rules = *site.find("dynamic");
    const auto reject = [&](const auto& field, const Value& value) {
        auto altered = rules;
        altered.set(field, value);
        site.set("dynamic", altered);
        CHECK_THROWS(profiles::compile(catalog));
    };
    reject("action", "submit");
    reject("script", "return 42");
    reject("control", "");
    reject("container", ".nested");
    reject("rows", "xpath://article");
    reject("max_actions", 0);
    reject("settle_ms", 1001);
    site.set("dynamic", rules);
    site.set("render_html", false);
    CHECK_THROWS(profiles::compile(catalog));
}

TEST(application_chromium_constrained_freshness_and_static_completion) {
    using namespace ghn;
    if (!sealed_available()) return;
    Application app;
    auto policy = sealed_policy(temp_dir());
    policy.set("ready_selector", "body");
    policy.set("settle_seconds", 0.1);
    SealedBrowser browser(policy);
    auto catalog = application_catalog("application");
    auto& site = *catalog.find("sites")->find("port");
    const auto& limits = *app.inventory.find("constrained");
    site.find("dynamic")->set("max_actions", limits.integer("actions"));
    site.set("max_pages_per_run", limits.integer("pages"));
    site.set("max_items_per_run", 4);
    site.set("adaptive_revisit", fields({{"min_seconds", 60}, {"max_seconds", 240}}));
    const auto spec = profiles::compile(catalog).plans.at("monitor").spec;
    Pages run;
    app.install(run, browser);
    std::map<std::string, long long> versions;
    const auto edit = app.root + "story/3", fresh = app.root + "story/fresh";
    int lag = -1, new_lag = -1;
    for (int poll = 0; poll <= 5; ++poll) {
        run.clock += 120;
        if (poll == 2) {
            CHECK_EQ(versions[edit], 1);
            run.web[edit] = {answer(words("Update", "The harbour bureau moved the opening date to summer."))};
            run.web[fresh] = {answer(words("Today", "The harbour bureau announced a new ferry today."))};
            run.web[app.root + "start"].front().body += R"(<a href="/story/fresh">Today</a>)";
        }
        if (poll == 4) run.web[app.root + "start"] = {answer(R"(<body id="complete"><a href="/story/3">3</a></body>)")};
        Runner engine(run, run.state, run.pacer, run.decisions, run.options);
        const auto result = engine.run(spec, "round" + std::to_string(poll));
        CHECK(result.items.size() <= 4);
        const auto& stages = *result.receipt.find("coverage")->find("stages");
        if (poll >= 4) {
            CHECK(stages.has("route_static"));
            CHECK(!stages.has("route_chromium"));
        } else
            CHECK(stages.has("dynamic_action_limit"));
        for (const auto& item : result.items) {
            const auto url = item.str("url");
            CHECK_EQ(++versions[url], item.integer("version"));
            if (url == edit && item.integer("version") == 2) lag = poll - 1;
            if (url == fresh) new_lag = poll - 1;
        }
    }
    std::clog << "application freshness edit=" << lag << " new=" << new_lag << " versions=" << versions.size() + 1
              << "\n";
    CHECK(lag >= 1 && lag <= limits.integer("revisit_rounds"));
    CHECK(new_lag >= 1 && new_lag <= limits.integer("max_fresh_lag_rounds"));
}
