// What a site file can ask for beyond a plain page: Tor, a session from the environment, search
// seeds, JSON feeds, sitemaps, sections, linked documents, what to keep, the site's own pace, a
// person's open browser, and any forum described by selectors ([sites.thread]).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <sstream>
#include <thread>

#include "fake_service.hpp"
#include "fetch.hpp"
#include "forum.hpp"
#include "html.hpp"
#include "item.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "profiles.hpp"
#include "runner.hpp"
#include "search.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "try.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

using namespace ghn;

std::string temp_dir();

namespace {

const std::string kFixtures = GHN_FIXTURES;

struct Net : Transport {
    std::map<std::string, Response> pages;
    std::vector<FetchRequest> requests;
    Response get(const FetchRequest& req) override {
        requests.push_back(req);
        Response r;
        if (auto it = pages.find(req.url); it != pages.end()) r = it->second;
        else { r.status = 404; r.headers["content-type"] = "text/html"; }
        r.url = req.url;
        if (r.final_url.empty()) r.final_url = req.url;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "none"; }
    void page(const std::string& url, const std::string& body, const std::string& type = "text/html; charset=utf-8", int status = 200) {
        Response r;
        r.status = status;
        r.headers["content-type"] = type;
        r.body = body;
        pages[url] = r;
    }
    int count(const std::string& url) const {
        return static_cast<int>(std::count_if(requests.begin(), requests.end(), [&](const auto& r) { return r.url == url; }));
    }
    const FetchRequest* last(const std::string& url) const {
        for (auto it = requests.rbegin(); it != requests.rend(); ++it) if (it->url == url) return &*it;
        return nullptr;
    }
};

struct Bench {
    std::string dir = temp_dir();
    double clock = 1796808000.0;  // 2026-12-09T09:20:00Z
    State state{dir + "/state", true};
    std::vector<double> waits;
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { waits.push_back(s); clock += s; }, 11, 1e9};
    Decisions decisions;
    Net net;
    RunnerOptions options;
    Bench() {
        decisions.load_toml(R"(schema = "ghimera.decisions/1"
[[decision]]
id = "test.reach"
sources = ["forum_web", "outlet_fetch", "web_news"]
hosts = ["site.test", "files.test", "abcdefghijklmnop.onion"]
decision = "collect"
robots = "obey"
)");
        net.page("https://site.test/robots.txt", "", "text/plain", 404);
        options.egress = "node";
        options.robots = std::make_shared<RobotsCache>();
    }
    RunResult run(const Spec& spec) {
        Runner runner(net, state, pacer, decisions, options);
        auto result = runner.run(spec, utc_stamp(clock));
        for (const auto& item : result.items) check_item(item);
        return result;
    }
};

Spec watch(const std::string& site, const std::string& source = "outlet_fetch", const std::string& schema = "ghimera.watch/2") {
    return load_spec_toml("schema = \"" + schema + "\"\nwatch_id = \"reach\"\ntitle = \"Reach\"\nrecord_source = \"" + source +
                          "\"\nschedule = \"*/30 * * * *\"\n[[sites]]\nsite_id = \"s\"\nhosts = [\"site.test\"]\n" + site);
}

std::string refused_because(const std::string& site, const std::string& source = "outlet_fetch") {
    try { watch(site, source); } catch (const SpecError& e) { return e.what(); }
    return "";
}

bool refused(const RunResult& r, const std::string& reason) {
    for (const auto& x : r.receipt.find("refusals")->as_array()) if (x.str("reason") == reason) return true;
    return false;
}

std::string article(const std::string& title, const std::string& text) {
    return "<html><head><title>" + title + "</title></head><body><h1>" + title + "</h1><article><p>" + text + "</p></article></body></html>";
}

std::vector<const json::Value*> posts(const RunResult& r) {
    std::vector<const json::Value*> out;
    for (const auto& item : r.items) if (item.find("watch")->str("item_kind") == "forum_post") out.push_back(&item);
    return out;
}

const json::Value* thread(const RunResult& r) {
    for (const auto& item : r.items) if (item.has("conversation")) return &item;
    return nullptr;
}

const std::string kList = "seeds = [{ url = \"https://site.test/\", kind = \"list\" }]\nfollow = ['/news/\\d+$']\n";

}  // namespace

TEST(recipes_without_the_new_settings_keep_their_digest) {
    const auto plain = watch(kList);
    for (const char* key : {"route", "session", "explore", "read_linked", "keep", "thread", "render_when", "attended_browser", "references"})
        CHECK(!plain.canonical_value.find("sites")->as_array().front().has(key));
    CHECK(!plain.canonical_value.find("sites")->as_array().front().find("robots")->has("crawl_delay"));
    for (const char* line : {"route = \"tor\"\n", "explore = ['/x/']\n", "read_linked = ['x']\n", "keep = { keywords = [\"a\"] }\n", "references = { discover_cited_by = true }\n"})
        CHECK_THROWS(watch(kList + line, "outlet_fetch", "ghimera.watch/1"));
}

TEST(a_tor_site_goes_through_the_proxy_and_never_direct) {
    Bench b;
    const auto spec = watch("route = \"tor\"\n" + kList);
    b.net.page("https://site.test/", "<a href='/news/1'>One</a>");
    b.net.page("https://site.test/news/1", article("One", "Read through Tor."));
    CHECK(refused(b.run(spec), "tor_unavailable"));
    CHECK(b.net.requests.empty());  // not even robots.txt
    b.clock += 400;
    b.options.tor_proxy = "socks5h://127.0.0.1:9050";
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().find("watch")->str("egress"), std::string("tor"));
    for (const auto& request : b.net.requests) {
        CHECK_EQ(request.proxy, std::string("socks5h://127.0.0.1:9050"));
        CHECK(starts_with(request.isolation, "ghimera-"));
    }
    const std::string onion = "schema = \"ghimera.watch/2\"\nwatch_id = \"o\"\ntitle = \"O\"\nrecord_source = \"forum_web\"\nschedule = \"0 * * * *\"\n"
        "[[sites]]\nsite_id = \"o\"\nhosts = [\"2gzyxa5ihm7nsggfxnu52rck2vv4rvmdlkiu3zzui5du4xyclen53wid.onion\"]\nseeds = [{ url = \"http://2gzyxa5ihm7nsggfxnu52rck2vv4rvmdlkiu3zzui5du4xyclen53wid.onion/a\", kind = \"item\" }]\n";
    CHECK_THROWS(load_spec_toml(onion));
    CHECK_EQ(load_spec_toml(onion + "route = \"tor\"\n").sites.front().via_tor, true);
}

// A SOCKS5 proxy for one connection: checks that the name arrives unresolved, then serves a page.
TEST(curl_hands_the_name_to_tor_unresolved_and_isolates_each_site) {
    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK_EQ(::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof address), 0);
    ::listen(server, 1);
    socklen_t size = sizeof address;
    ::getsockname(server, reinterpret_cast<sockaddr*>(&address), &size);
    std::string host, user;
    std::thread proxy([&] {
        const int c = ::accept(server, nullptr, nullptr);
        const auto take = [&](size_t n) {
            std::string out(n, '\0');
            for (size_t got = 0; got < n;) {
                const auto k = ::recv(c, out.data() + got, n - got, 0);
                if (k <= 0) return std::string();
                got += static_cast<size_t>(k);
            }
            return out;
        };
        const auto length = [&] { const auto one = take(1); return one.empty() ? size_t(0) : size_t(static_cast<unsigned char>(one[0])); };
        take(1);
        take(length());
        ::send(c, "\x05\x02", 2, 0);
        take(1);
        user = take(length());
        take(length());
        ::send(c, "\x01\x00", 2, 0);
        if (take(4) == std::string("\x05\x01\x00\x03", 4)) host = take(length());
        take(2);
        ::send(c, "\x05\x00\x00\x01\x00\x00\x00\x00\x00\x00", 10, 0);
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            const auto one = take(1);
            if (one.empty()) break;
            request += one;
        }
        const std::string answer = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 5\r\nConnection: close\r\n\r\nonion";
        ::send(c, answer.data(), answer.size(), 0);
        ::close(c);
    });
    CurlTransport curl;
    FetchRequest request;
    request.url = "http://abcdefghijklmnop.onion/a";
    request.timeout = 5;
    std::string why;  // without the proxy an onion name is refused, not looked up
    try { curl.get(request); } catch (const FetchError& e) { why = e.what(); }
    CHECK(why.find("only read through Tor") != std::string::npos);
    request.proxy = "socks5h://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    request.isolation = "ghimera-one";
    const auto response = curl.get(request);
    proxy.join();
    ::close(server);
    CHECK_EQ(response.body, std::string("onion"));
    CHECK_EQ(host, std::string("abcdefghijklmnop.onion"));
    CHECK_EQ(user, std::string("ghimera-one"));
    request.url = "http://10.0.0.1/";
    CHECK_THROWS(curl.get(request));
}

TEST(a_session_comes_from_the_environment_and_stays_on_its_paths) {
    Bench b;
    const auto spec = watch(kList + "[sites.session]\nreason = \"G's own subscription\"\n"
                            "headers = [{ name = \"Cookie\", env = \"REACH_SESSION\", paths = [\"/news\"] }]\n");
    b.net.page("https://site.test/", "<a href='/news/1'>One</a>");
    b.net.page("https://site.test/news/1", article("One", "For members."));
    ::unsetenv("REACH_SESSION");
    CHECK(refused(b.run(spec), "session_unavailable"));
    b.clock += 400;
    ::setenv("REACH_SESSION", "sid=secret-value", 1);
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    const auto* page = b.net.last("https://site.test/news/1");
    CHECK_EQ(page->credentials.size(), size_t(1));
    CHECK_EQ(page->credentials.front().value, std::string("sid=secret-value"));
    CHECK(b.net.last("https://site.test/robots.txt")->credentials.empty());
    CHECK(json::dump(r.items.front()).find("secret-value") == std::string::npos);
    CHECK(json::dump(r.receipt).find("secret-value") == std::string::npos);
    CHECK(json::dump(spec.canonical_value).find("secret-value") == std::string::npos);
    CHECK(under_path("/news/1", "/news") && under_path("/news", "/news") && under_path("/a", "/"));
    CHECK(!under_path("/newsroom", "/news") && !under_path("/news/%2e%2e/x", "/news") && !under_path("/news/../x", "/news"));
    CHECK(refused_because(kList + "[sites.session]\nreason = \"r\"\nheaders = [{ name = \"X-Forwarded-For\", env = \"A\" }]\n").find("authorization, cookie or an x- header") != std::string::npos);
    CHECK(refused_because(kList + "[sites.session]\nreason = \"r\"\nheaders = [{ name = \"cookie\", env = \"sid=abc\" }]\n").find("never the value") != std::string::npos);
}

TEST(search_answers_become_leads_only_for_the_sites_own_pages) {
    Bench b;
    Worker worker({"python3", kFixtures + "/reach_worker.py"}, 20);
    const auto spec = watch("seeds = [{ url = \"https://site.test/\", kind = \"search\", query = \"site.test harbour\", every_seconds = 3600 }]\nfollow = ['/news/\\d+$']\n");
    b.net.page("https://site.test/news/7", article("Seven", "Found by search."));
    CHECK(refused(b.run(spec), "search_unavailable"));
    b.options.worker = &worker;
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().str("url"), std::string("https://site.test/news/7"));
    CHECK_EQ(b.net.count("https://elsewhere.test/news/8") + b.net.count("https://site.test/about"), 0);
    CHECK_EQ(r.receipt.find("worker_calls")->find("ground_search")->integer("answered"), 1);
    b.clock += 1800;
    const auto again = b.run(spec);  // inside every_seconds: not asked, so not paid for, twice
    CHECK(!again.receipt.find("worker_calls") || !again.receipt.find("worker_calls")->has("ground_search"));
}

namespace {

// Search engines for a bench: each word of a question has its answers.
struct Engines {
    FakeWire wire;
    std::map<std::string, std::vector<std::string>> answers;
    std::vector<std::string> asked;
    std::unique_ptr<Searcher> searcher;
    explicit Engines(const std::string& more = "") {
        searcher = std::make_unique<Searcher>(search_plan(toml_to_json("[search]\nschema = \"chimera.searxng/1\"\nendpoint = \"https://search.test/search\"\nlanguage = \"all\"\n" + more)), wire);
        wire.answer = [this](const FakeWire::Call& call) {
            asked.push_back(call.request.query);
            std::string rows;
            for (const auto& [word, urls] : answers)
                if (call.request.query.find(word) != std::string::npos)
                    for (const auto& url : urls) rows += (rows.empty() ? "" : ",") + ("{\"url\":\"" + url + "\",\"title\":\"T\"}");
            return FakeWire::json("{\"results\":[" + rows + "]}");
        };
    }
};

std::string refusals(const RunResult& r) {
    std::string out;
    for (const auto& x : r.receipt.find("refusals")->as_array()) out += x.str("host") + " " + x.str("reason") + ": " + x.str("detail") + "\n";
    return out;
}

const json::Value* item_at(const RunResult& r, const std::string& url) {
    for (const auto& item : r.items) if (item.str("url") == url) return &item;
    return nullptr;
}

void decide(Bench& b, const std::string& id, const std::string& hosts, const std::string& decision = "collect") {
    b.decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"" + id + "\"\nsources = [\"outlet_fetch\"]\nhosts = [" + hosts +
                          "]\ndecision = \"" + decision + "\"\nrobots = \"obey\"\n");
}

int contacts(const Bench& b, const std::string& host) {
    return static_cast<int>(std::count_if(b.net.requests.begin(), b.net.requests.end(), [&](const auto& r) { return url_host(r.url) == host; }));
}

}  // namespace

TEST(search_goes_straight_to_the_engines_when_they_are_given) {
    Bench b;
    Engines engines("[limits]\ncalls_per_day = 2\n");
    engines.answers["harbour"] = {"https://site.test/news/7#top", "https://elsewhere.test/news/8", "https://site.test/about"};
    b.options.search = engines.searcher.get();
    b.net.page("https://site.test/news/7", article("Seven", "Found by search."));
    const auto spec = watch("seeds = [{ url = \"https://site.test/\", kind = \"search\", query = \"site.test harbour\", every_seconds = 3600, language = \"ja\" }]\nfollow = ['/news/\\d+$']\n");
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    const auto* found = r.items.front().find("provider_record")->find("found_by");
    CHECK_EQ(found->str("query") + " " + found->str("provider"), std::string("site.test harbour searxng/search-api/1"));
    CHECK(engines.asked.front().find("&language=ja&") != std::string::npos);
    CHECK_EQ(json::dump(*r.receipt.find("searches")), std::string(R"({"searxng":{"calls":1,"failed":0,"answers":3,"calls_today":1}})"));
    CHECK_EQ(r.receipt.find("sites")->find("s")->integer("search_answers_elsewhere"), 2);
    CHECK_EQ(contacts(b, "elsewhere.test"), 0);
    b.clock += 1800;
    CHECK(!b.run(spec).receipt.has("searches"));
    b.clock += 3700;
    b.run(spec);
    b.clock += 3700;
    CHECK(refused(b.run(spec), "search_limit"));
    CHECK_EQ(engines.asked.size(), size_t(2));
}

TEST(a_blocked_site_is_searched_for_without_the_worker) {
    Bench b;
    Engines engines;
    engines.answers["agenda"] = {"https://files.test/cited", "https://undecided.test/x"};
    const auto spec = watch(kList + "[sites.grounding]\nquery = \"public agenda\"\n");
    b.net.page("https://site.test/", "", "text/html", 403);
    b.net.page("https://files.test/cited", article("Cited", "Found elsewhere."));
    b.net.page("https://files.test/robots.txt", "", "text/plain", 404);
    CHECK(refused(b.run(spec), "grounding_unavailable"));
    b.clock += 30000;
    b.options.search = engines.searcher.get();
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().find("grounding")->str("provider"), std::string("searxng/search-api/1"));
    CHECK_EQ(r.receipt.find("grounded")->as_array().front().integer("leads"), 2);
}

TEST(an_open_web_search_reads_decided_hosts_and_names_the_others_once) {
    Bench b;
    Engines engines;
    engines.answers["ferry"] = {"https://site.test/news/7", "https://a.test/1", "https://a.test/2", "https://new.test/1", "https://new.test/2",
                                "https://denied.test/1", "https://refused.test/1", "https://b.test/1", "https://a.test/stop/3"};
    b.options.search = engines.searcher.get();
    decide(b, "test.open", "\"a.test\", \"b.test\", \"denied.test\"");
    decide(b, "test.refuse", "\"refused.test\"", "refuse");
    for (const char* url : {"https://site.test/news/7", "https://a.test/1", "https://a.test/2", "https://b.test/1", "https://new.test/1", "https://new.test/2"})
        b.net.page(url, article(url, "An answer about the ferry."));
    const auto spec = watch("seeds = [{ url = \"https://site.test/\", kind = \"search\", query = \"island ferry\", every_seconds = 86400, open_web = true, "
                            "deny_hosts = [\".denied.test\"], max_new_hosts = 1 }]\nstop = ['/stop/']\nterms_decision = \"test.reach\"\n"
                            "cookies = { sid = \"own\" }\ncookie_reason = \"public preference\"\n");
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(3));
    const auto* open = item_at(r, "https://a.test/1");
    CHECK(open != nullptr);
    CHECK_EQ(open->find("watch")->str("site_id"), std::string("s.elsewhere"));
    CHECK_EQ(open->find("provenance")->str("terms_decision_id"), std::string("test.open"));
    CHECK_EQ(open->find("provider_record")->find("found_by")->str("query"), std::string("island ferry"));
    CHECK(!open->find("provider_record")->find("found_by")->has("tries"));
    CHECK(b.net.last("https://a.test/1")->cookies.empty() && !b.net.last("https://site.test/news/7")->cookies.empty());
    CHECK_EQ(refusals(r), std::string("new.test terms_undecided: waiting for a decision; pages found there: 2\n"));
    for (const char* host : {"new.test", "denied.test", "refused.test", "b.test"}) CHECK_EQ(contacts(b, host), 0);
    CHECK_EQ(r.receipt.find("sites")->find("s")->integer("elsewhere_refused_by_decision"), 1);

    // The next run asks no engine, has room for one more host, and still names what waits.
    b.clock += 1800;
    const auto next = b.run(spec);
    CHECK(item_at(next, "https://b.test/1") != nullptr && next.items.size() == 1);
    CHECK_EQ(refusals(next), refusals(r));
    CHECK_EQ(engines.asked.size(), size_t(1));

    // Once the decision is recorded, the pages that waited are read.
    decide(b, "test.new", "\"new.test\"");
    b.clock += 1800;
    const auto decided = b.run(spec);
    CHECK_EQ(decided.items.size(), size_t(2));
    CHECK_EQ(refusals(decided), std::string());
    b.clock += 1800;
    CHECK_EQ(b.run(spec).items.size(), size_t(0));

    Bench narrow;
    narrow.options.search = engines.searcher.get();
    decide(narrow, "test.open", "\"a.test\", \"b.test\"");
    narrow.net.pages = b.net.pages;
    const auto only = narrow.run(watch("seeds = [{ url = \"https://site.test/\", kind = \"search\", query = \"island ferry\", open_web = true, allow_hosts = [\"b.test\"] }]\n"));
    CHECK_EQ(only.items.size(), size_t(2));
    CHECK_EQ(contacts(narrow, "a.test"), 0);
    const std::string seed = "seeds = [{ url = \"https://site.test/\", kind = \"search\", query = \"island ferry\", ";
    CHECK(refused_because(seed + "max_new_hosts = 3 }]\n").find("need open_web = true") != std::string::npos);
    CHECK(refused_because(seed + "open_web = true, allow_hosts = [\"10.0.0.1\"] }]\n").find("allow_hosts") != std::string::npos);
    CHECK(!watch(seed + "every_seconds = 600 }]\n").canonical_value.find("sites")->as_array().front().find("seeds")->as_array().front().has("open_web"));
}

TEST(a_page_on_the_open_web_that_moves_reaches_no_undecided_host) {
    Bench b;
    Engines engines;
    engines.answers["ferry"] = {"https://a.test/old", "https://a.test/gone", "https://moved.test/1"};
    b.options.search = engines.searcher.get();
    decide(b, "test.open", "\"a.test\", \"moved.test\"");
    Response move;
    move.status = 301;
    move.headers = {{"location", "https://www.a.test/old"}};
    b.net.pages["https://a.test/old"] = move;
    b.net.page("https://a.test/gone", "", "text/html", 500);
    b.net.page("https://moved.test/1", article("One", "Stays."));
    const auto spec = watch("seeds = [{ url = \"https://site.test/\", kind = \"search\", query = \"island ferry\", open_web = true }]\n");
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(contacts(b, "www.a.test"), 0);
    CHECK(b.net.last("https://a.test/old")->follow_redirects == false);
    CHECK_EQ(r.receipt.find("sites")->find("s.elsewhere")->integer("moved_to_another_host"), 1);
    b.clock += 1800;
    CHECK(refusals(b.run(spec)).find("www.a.test terms_undecided") != std::string::npos);
    decide(b, "test.www", "\"www.a.test\"");
    b.net.page("https://www.a.test/old", article("Old", "Now at www."));
    b.clock += 1800;
    const auto found = b.run(spec);
    CHECK_EQ(item_at(found, "https://www.a.test/old")->find("provider_record")->find("found_by")->str("moved_from"), std::string("https://a.test/old"));
    const auto tried = b.net.count("https://a.test/gone");
    b.clock += 1800;
    b.run(spec);
    CHECK_EQ(b.net.count("https://a.test/gone"), tried);  // three runs, then let go
}

TEST(robots_on_the_open_web_may_move_only_to_a_host_that_may_be_contacted) {
    struct Moving : Net {
        std::map<std::string, bool> followed;
        Response get(const FetchRequest& req) override {
            if (req.url == "https://bare.test/robots.txt")
                for (const char* target : {"https://www.bare.test/robots.txt", "https://other.test/robots.txt", "http://www.bare.test/robots.txt"})
                    followed[target] = req.follow_redirects && req.allow_redirect(target);
            return Net::get(req);
        }
    } net;
    Bench b;
    Engines engines;
    engines.answers["ferry"] = {"https://bare.test/1"};
    b.options.search = engines.searcher.get();
    decide(b, "test.open", "\"bare.test\", \"www.bare.test\"");
    net.page("https://bare.test/1", article("One", "Read."));
    Runner runner(net, b.state, b.pacer, b.decisions, b.options);
    const auto r = runner.run(watch("seeds = [{ url = \"https://site.test/\", kind = \"search\", query = \"island ferry\", open_web = true }]\n"), "run");
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK(net.followed.at("https://www.bare.test/robots.txt") && !net.followed.at("https://other.test/robots.txt") && !net.followed.at("http://www.bare.test/robots.txt"));
    CHECK(refusals(r).find("other.test terms_undecided") != std::string::npos);
}

TEST(a_cited_document_is_followed_off_the_list_under_the_same_rule) {
    Bench b;
    decide(b, "test.open", "\"papers.test\", \"far.test\"");
    b.net.page("https://site.test/", "<a href='/news/1'>One</a>");
    b.net.page("https://site.test/news/1", "<h1>One</h1><article><p>See <a href='https://papers.test/doc/a'>the paper</a>, <a href='https://unknown.test/doc/b'>another</a>, "
                                           "<a href='https://ads.test/x'>an advert</a> and <a href='https://no.test/doc/c'>one more</a>.</p></article>");
    b.net.page("https://papers.test/doc/a", "<h1>Paper</h1><article><p>It cites <a href='https://far.test/doc/z'>an older one</a>.</p></article>");
    b.net.page("https://far.test/doc/z", article("Older", "Two steps away."));
    const std::string plain = kList + "read_linked = ['/doc/']\n";
    CHECK_EQ(b.run(watch(plain)).items.size(), size_t(1));  // as before: never off the list
    CHECK_EQ(contacts(b, "papers.test"), 0);
    const auto rules = [&](const std::string& more) { return plain + "[sites.references]\noutside_scope = \"observed_public\"\ndenied_hosts = [\"no.test\"]\n" + more; };
    Bench one;
    one.net.pages = b.net.pages;
    decide(one, "test.open", "\"papers.test\", \"far.test\"");
    const auto r = one.run(watch(rules("")));
    CHECK_EQ(r.items.size(), size_t(2));
    const auto& paper = *item_at(r, "https://papers.test/doc/a")->find("provider_record")->find("found_by");
    CHECK_EQ(json::dump(paper), std::string(R"({"how":"linked","page":"https://site.test/news/1"})"));
    CHECK_EQ(refusals(r), std::string("unknown.test terms_undecided: waiting for a decision; pages found there: 1\n"));
    CHECK_EQ(contacts(one, "unknown.test") + contacts(one, "ads.test") + contacts(one, "no.test") + contacts(one, "far.test"), 0);
    one.clock += 1800;
    CHECK_EQ(one.run(watch(rules(""))).items.size(), size_t(0));

    Bench two;
    two.net.pages = b.net.pages;
    decide(two, "test.open", "\"papers.test\", \"far.test\"");
    const auto deep = watch(rules("max_hops = 2\nmax_extra_hosts = 1\n"));
    two.run(deep);
    two.clock += 1800;
    CHECK(item_at(two.run(deep), "https://far.test/doc/z") != nullptr);
    CHECK(refused_because(kList + "[sites.references]\noutside_scope = \"observed_public\"\n").find("read_linked") != std::string::npos);
}

TEST(pages_that_cite_a_new_page_are_searched_for) {
    Bench b;
    Engines engines("[limits]\ncalls_per_day = 2\n");
    engines.answers["cites"] = {"https://site.test/news/1", "https://site.test/reply/9", "https://blog.test/about-it", "https://unknown.test/x", "https://blog.test/third"};
    decide(b, "test.open", "\"blog.test\"");
    b.net.page("https://site.test/", "<a href='/news/1'>One</a>");
    b.net.page("https://site.test/news/1", article("The {url} port", "First."));
    b.net.page("https://site.test/reply/9", article("Reply", "On the same site."));
    b.net.page("https://blog.test/about-it", article("About it", "It cites the page."));
    const std::string rules = kList + "[sites.references]\ndiscover_cited_by = true\ncited_by_query_template = 'cites \"{title}\" \"{url}\"'\nmax_query_title_chars = 9\nmax_candidates_per_parent = 3\n";
    const auto spec = watch(rules + "outside_scope = \"observed_public\"\n");
    CHECK(refused(b.run(spec), "search_unavailable"));
    b.options.search = engines.searcher.get();
    b.clock += 1800;
    const auto r = b.run(spec);
    CHECK_EQ(engines.asked.size(), size_t(1));  // one page kept, one search
    CHECK(engines.asked.front().find("q=cites+%22The+%7Burl%7D%22+%22https%3A%2F%2Fsite.test%2Fnews%2F1%22&") != std::string::npos);
    const auto& found = *item_at(r, "https://blog.test/about-it")->find("provider_record")->find("found_by");
    CHECK_EQ(found.str("how") + " " + found.str("page") + " " + found.str("provider"), std::string("cited_by https://site.test/news/1 searxng/search-api/1"));
    CHECK_EQ(refusals(r), std::string("unknown.test terms_undecided: waiting for a decision; pages found there: 1\n"));
    CHECK_EQ(contacts(b, "unknown.test") + b.net.count("https://blog.test/third"), 0);
    b.clock += 1800;
    CHECK(item_at(b.run(spec), "https://site.test/reply/9") != nullptr);  // through the site's own rules
    b.clock += 1800;
    b.run(spec);
    CHECK_EQ(engines.asked.size(), size_t(1));  // pages found this way start no search of their own

    Bench inside;
    inside.net.pages = b.net.pages;
    inside.options.search = engines.searcher.get();
    const auto own = inside.run(watch(rules));
    CHECK_EQ(refusals(own), std::string());  // outside_scope = "refuse": only the site's own pages
    CHECK_EQ(contacts(inside, "blog.test"), 0);
    CHECK(refused_because(kList + "[sites.references]\ndiscover_cited_by = true\ncited_by_query_template = \"{title} only\"\n").find("{title} and {url}") != std::string::npos);
    CHECK(refused_because(kList + "[sites.conversation]\ndialect = \"5ch\"\n[sites.references]\ndiscover_cited_by = true\n", "forum_web").find("not forums") != std::string::npos);
}

TEST(a_persons_open_browser_reads_pages_and_a_login_is_recorded_not_passed) {
    Bench b;
    Worker worker({"python3", kFixtures + "/reach_worker.py"}, 20);
    const auto spec = watch("attended_browser = true\nseeds = [{ url = \"https://site.test/members/1\", kind = \"item\" }, { url = \"https://site.test/members/2\", kind = \"item\" }]\n");
    CHECK(refused(b.run(spec), "attended_browser_unavailable"));
    b.options.worker = &worker;
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().str("title"), std::string("Seen in a browser"));
    CHECK_EQ(r.items.front().find("provider_record")->find("http")->str("source"), std::string("attended_browser"));
    CHECK(refused(r, "blocked"));
    CHECK_EQ(b.net.count("https://site.test/members/1"), 0);  // only robots.txt went over plain HTTP
    CHECK_EQ(b.net.count("https://site.test/robots.txt"), 1);
}

TEST(a_json_feed_is_a_feed) {
    Bench b;
    b.net.page("https://site.test/feed.json", R"({"version":"https://jsonfeed.org/version/1.1","title":"F","items":[
        {"id":"1","url":"/news/1","title":"One","date_published":"2026-12-08T10:00:00+09:00"},
        {"id":"https://site.test/news/2"},{"id":"3"}]})", "application/feed+json");
    b.net.page("https://site.test/news/1", article("One", "First."));
    b.net.page("https://site.test/news/2", article("Two", "Second."));
    const auto r = b.run(watch("seeds = [{ url = \"https://site.test/feed.json\", kind = \"feed\" }]\nfollow = ['/news/']\n"));
    CHECK_EQ(r.items.size(), size_t(2));
    CHECK_EQ(r.items.front().str("published_at"), std::string("2026-12-08T10:00:00+09:00"));
    CHECK_THROWS(json_feed_entries("{\"items\":[]}", "https://site.test/"));
}

TEST(an_ordinary_site_can_start_from_its_sitemap) {
    Bench b;
    b.net.page("https://site.test/sitemap.xml", "<?xml version=\"1.0\"?><sitemapindex xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\"><sitemap><loc>https://site.test/map-1.xml</loc></sitemap></sitemapindex>", "application/xml");
    b.net.page("https://site.test/map-1.xml", "<?xml version=\"1.0\"?><urlset xmlns=\"http://www.sitemaps.org/schemas/sitemap/0.9\"><url><loc>https://site.test/news/1</loc></url><url><loc>https://site.test/shop/1</loc></url></urlset>", "application/xml");
    b.net.page("https://site.test/news/1", article("One", "From the map."));
    const auto spec = watch("seeds = [{ url = \"https://site.test/sitemap.xml\", kind = \"sitemap\" }]\nfollow = ['/news/\\d+$']\n");
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(b.net.count("https://site.test/shop/1"), 0);
    b.clock += 1800;
    CHECK_EQ(b.run(spec).items.size(), size_t(0));
    CHECK_EQ(b.net.count("https://site.test/news/1"), 1);
}

TEST(sections_are_explored_to_a_depth_and_take_turns) {
    Bench b;
    b.net.page("https://site.test/", "<a href='/section/a'>A</a><a href='/section/b'>B</a><a href='/news/1'>One</a>");
    b.net.page("https://site.test/section/a", "<a href='/news/2'>Two</a><a href='/section/deep'>Deep</a>");
    b.net.page("https://site.test/section/b", "<a href='/news/3'>Three</a>");
    b.net.page("https://site.test/section/deep", "<a href='/news/4'>Four</a>");
    for (int i = 1; i <= 4; ++i) b.net.page("https://site.test/news/" + std::to_string(i), article("N" + std::to_string(i), "Text."));
    const auto one = watch(kList + "explore = ['/section/']\nmax_pages_per_run = 2\n");
    CHECK_EQ(b.run(one).items.size(), size_t(2));  // home and section a
    b.clock += 1800;
    CHECK_EQ(b.run(one).items.size(), size_t(1));  // home unchanged, section b's turn
    CHECK_EQ(b.net.count("https://site.test/section/deep"), 0);
    Bench deep;
    deep.net.pages = b.net.pages;
    CHECK_EQ(deep.run(watch(kList + "explore = ['/section/']\nexplore_depth = 2\nmax_pages_per_run = 10\n")).items.size(), size_t(4));
}

TEST(documents_an_article_links_to_are_read_one_step_away) {
    Bench b;
    b.net.page("https://site.test/", "<a href='/news/1'>One</a>");
    b.net.page("https://site.test/news/1", "<h1>One</h1><article><p>See <a href='/docs/a'>the paper</a> and <a href='/other'>more</a>.</p></article>");
    b.net.page("https://site.test/docs/a", "<h1>Paper</h1><article><p>It cites <a href='/docs/b'>another</a>.</p></article>");
    b.net.page("https://site.test/docs/b", article("Another", "Two steps away."));
    const auto spec = watch(kList + "read_linked = ['/docs/']\n");
    CHECK_EQ(b.run(spec).items.size(), size_t(1));
    b.clock += 1800;
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().str("title"), std::string("Paper"));
    CHECK_EQ(r.items.front().find("provider_record")->str("linked_from"), std::string("https://site.test/news/1"));
    b.clock += 1800;
    CHECK_EQ(b.run(spec).items.size(), size_t(0));
    CHECK_EQ(b.net.count("https://site.test/docs/b") + b.net.count("https://site.test/other"), 0);
}

TEST(a_site_keeps_only_the_words_and_languages_it_names) {
    Bench b;
    b.net.page("https://site.test/", "<a href='/news/1'>One</a><a href='/news/2'>Two</a>");
    b.net.page("https://site.test/news/1", article("Harbour works", "The port."));
    b.net.page("https://site.test/news/2", article("Cooking", "Rice."));
    const auto spec = watch(kList + "revisit_after_seconds = [1800]\nkeep = { keywords = [\"harbour\", \"基地\"] }\n");
    const auto r = b.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().str("title"), std::string("Harbour works"));
    b.clock += 2000;
    b.net.page("https://site.test/news/2", article("Cooking", "Rice, by the harbour."));
    const auto later = b.run(spec);  // it now fits, and arrives as a new item
    CHECK_EQ(later.items.size(), size_t(1));
    CHECK_EQ(later.items.front().integer("version"), 1);
    CHECK_EQ(later.items.front().find("watch")->str("change"), std::string("new"));
    Bench other;
    other.net.pages = b.net.pages;
    const std::string english = "[sites.extraction]\nlanguage = \"en\"\n";
    CHECK_EQ(other.run(watch(kList + "keep = { languages = [\"ja\"] }\n" + english)).items.size(), size_t(0));
    Bench unknown;
    unknown.net.pages = b.net.pages;
    CHECK_EQ(unknown.run(watch(kList + "keep = { languages = [\"ja\"] }\n")).items.size(), size_t(2));  // undetermined is kept
}

TEST(the_sites_crawl_delay_is_obeyed_when_asked_for) {
    CHECK_EQ(RobotsRules::parse("User-agent: *\nCrawl-delay: 25\nDisallow: /x\n").crawl_delay(), 25.0);
    CHECK_EQ(RobotsRules::parse("User-agent: bot\nCrawl-delay: 25\n\nUser-agent: *\nDisallow:\n").crawl_delay(), 0.0);
    CHECK_EQ(RobotsRules::parse("User-agent: *\nCrawl-delay: soon\n").crawl_delay(), 0.0);
    const auto longest = [](const std::string& setting) {
        Bench b;
        b.net.page("https://site.test/robots.txt", "User-agent: *\nCrawl-delay: 25\n", "text/plain");
        b.net.page("https://site.test/", "<a href='/news/1'>One</a><a href='/news/2'>Two</a>");
        b.net.page("https://site.test/news/1", article("One", "a"));
        b.net.page("https://site.test/news/2", article("Two", "b"));
        CHECK_EQ(b.run(watch(kList + setting)).items.size(), size_t(2));
        return b.waits.empty() ? 0.0 : *std::max_element(b.waits.begin(), b.waits.end());
    };
    CHECK(longest("robots = { crawl_delay = true }\n") >= 20.0);
    CHECK(longest("") < 20.0);
}

TEST(one_site_can_have_its_own_pace) {
    const auto spec = watch(kList + "pace = { min_delay_seconds = 30, max_delay_seconds = 40 }\n");
    CHECK_EQ(spec.sites.front().pace->min_delay, 30.0);
    CHECK_EQ(spec.sites.front().pace->hourly_cap, 240);
    CHECK_EQ(spec.pace.min_delay, 4.0);
    Bench b;
    b.net.page("https://site.test/", "<a href='/news/1'>One</a>");
    b.net.page("https://site.test/news/1", article("One", "a"));
    CHECK_EQ(b.run(spec).items.size(), size_t(1));
    CHECK(!b.waits.empty() && *std::max_element(b.waits.begin(), b.waits.end()) >= 25.0);
    CHECK(refused_because(kList + "pace = { min_delay_seconds = 30 }\n").find("sites[s].pace") != std::string::npos);
    CHECK(refused_because(kList + "pace = { fast = true }\n").find("not a field") != std::string::npos);
}

TEST(seeds_without_room_are_named) {
    Bench b;
    b.net.page("https://site.test/", "<a href='/news/1'>One</a>");
    b.net.page("https://site.test/b", "<a href='/news/2'>Two</a>");
    b.net.page("https://site.test/news/1", article("One", "a"));
    const auto r = b.run(watch("max_pages_per_run = 1\nseeds = [{ url = \"https://site.test/\" }, { url = \"https://site.test/b\" }]\nfollow = ['/news/']\n"));
    CHECK(refused(r, "seeds_skipped"));
}

TEST(selectors_that_stop_matching_are_reported) {
    Bench b;
    std::string list;
    for (int i = 1; i <= 12; ++i) {
        list += "<a href='/news/" + std::to_string(i) + "'>n</a>";
        b.net.page("https://site.test/news/" + std::to_string(i), article("N" + std::to_string(i), "Text."));
    }
    b.net.page("https://site.test/", list);
    const auto r = b.run(watch(kList + "[sites.extraction]\nbody = [\"div.old-layout\"]\ntitle = [\"h1\"]\n"));
    CHECK_EQ(r.items.size(), size_t(12));  // the general reader still kept them
    CHECK(refused(r, "selector_stopped_matching"));
}

// ── any forum, described ──

namespace {

const std::string kBoard = R"toml(seeds = [{ url = "https://site.test/new/", kind = "list" }]
follow = ['^https://site\.test/topics/\d+/$']
item_id_pattern = '/topics/(?P<id>\d+)/'
[sites.extraction]
timezone = "Asia/Tokyo"
language = "ja"
[sites.thread]
post = "li.comment"
id = { selector = ".info", pattern = '^(\d+)\.' }
numbered = true
time = { selector = ".info a", pattern = '(\d{4}/\d{2}/\d{2}).*?(\d{2}:\d{2}:\d{2})' }
author = ".info .name"
anonymous = '^匿名$'
body = ".body"
counts = { likes = ".plus", dislikes = ".minus" }
pages = "{thread}{page}/"
list_row = "li.topic"
growth = '(\d+)コメント'
follow_growth_seconds = 600
pages_per_visit = 2
)toml";

std::string comment(int n, const std::string& text, int plus = 0) {
    return "<li class='comment'><p class='info'>" + std::to_string(n) + ". <span class='name'>匿名</span> <a href='/comment/1/" + std::to_string(n) +
           "/'>2026/12/09(水) 18:0" + std::to_string(n % 10) + ":07</a></p><div class='body'>" + text + "</div><span class='plus'>+" +
           std::to_string(plus) + "</span><span class='minus'>-1</span></li>";
}

std::string topic(const std::string& comments) { return "<html><h1>離島の港</h1><ul>" + comments + "</ul></html>"; }

void board(Bench& b, int count) {
    b.net.page("https://site.test/new/", "<ul><li class='topic'><a href='/topics/1/'>離島の港</a><span>" + std::to_string(count) + "コメント</span></li></ul>");
}

}  // namespace

TEST(a_forum_described_in_a_config_is_read_as_one_conversation) {
    Bench b;
    board(b, 5);
    b.net.page("https://site.test/topics/1/", topic(comment(1, "港の話をしよう", 12) + comment(2, "&gt;&gt;1 賛成")));
    b.net.page("https://site.test/topics/1/2/", topic(comment(3, "&gt;&gt;1 &gt;&gt;2 どうかな") + comment(4, "写真 <a href='https://files.test/a.jpg'>ここ</a>")));
    b.net.page("https://site.test/topics/1/3/", topic(comment(5, "おわり") + "<li><a href='/topics/1/2/'>前へ</a></li>"));
    const auto spec = watch(kBoard, "forum_web");
    const auto r = b.run(spec);
    CHECK(thread(r) != nullptr);
    const auto& conversation = *thread(r)->find("conversation");
    CHECK_EQ(conversation.str("platform"), std::string("forum"));
    CHECK_EQ(conversation.str("title"), std::string("離島の港"));
    CHECK_EQ(conversation.integer("post_count"), 4);  // two pages a visit
    CHECK(!conversation.find("complete")->as_bool());
    auto read = posts(r);
    CHECK_EQ(read.size(), size_t(4));
    CHECK_EQ(read[0]->str("published_at"), std::string("2026-12-09T18:01:07+09:00"));
    CHECK_EQ(read[0]->find("engagement")->integer("likes"), 12);
    CHECK_EQ(read[0]->find("thread")->str("post_kind"), std::string("thread_start"));
    CHECK(!read[0]->find("author"));  // 匿名 is nobody's name
    CHECK_EQ(read[2]->find("context")->find("replies_to")->size(), size_t(2));
    CHECK_EQ(read[2]->find("thread")->str("parent_id"), std::string("s/1#1"));
    CHECK_EQ(read[2]->find("watch")->str("final_url"), std::string("https://site.test/topics/1/2/"));
    CHECK_EQ(read[3]->find("watch")->find("links")->as_array().front().as_string(), std::string("https://files.test/a.jpg"));
    b.clock += 60;
    const auto rest = b.run(spec);  // the rest is read by the next run, without waiting for growth
    CHECK_EQ(posts(rest).size(), size_t(1));
    CHECK(thread(rest)->find("conversation")->find("complete")->as_bool());
    CHECK_EQ(thread(rest)->find("conversation")->integer("post_count"), 5);
    b.clock += 60;
    const auto calls = b.net.requests.size();
    CHECK(b.run(spec).items.empty());
    CHECK_EQ(b.net.requests.size(), calls + 1);  // only the list
}

TEST(a_page_past_the_end_can_redirect_to_the_first_and_a_picture_is_a_post) {
    Bench b;
    board(b, 2);
    const auto page = topic(comment(1, "一") + comment(2, "<img class='lazyload' data-src='https://img.test/a.jpeg'>"));
    b.net.page("https://site.test/topics/1/", page);
    b.net.page("https://site.test/topics/1/2/", topic(comment(1, "一") + comment(2, "二") + comment(3, "三")));
    b.net.pages["https://site.test/topics/1/2/"].final_url = "https://site.test/topics/1/";
    const auto r = b.run(watch(kBoard, "forum_web"));
    CHECK_EQ(posts(r).size(), size_t(3));
    CHECK_EQ(posts(r)[1]->find("watch")->find("links")->as_array().front().as_string(), std::string("https://img.test/a.jpeg"));
    CHECK(thread(r)->find("conversation")->find("complete")->as_bool());
}

TEST(an_answer_to_a_deleted_post_still_names_it) {
    Bench b;
    board(b, 2);
    b.net.page("https://site.test/topics/1/", topic(comment(1, "一") + comment(3, "&gt;&gt;2 どこ")));
    const auto r = b.run(watch(kBoard, "forum_web"));
    const auto& answered = *posts(r)[1]->find("provider_record")->find("post")->find("replies_to");
    CHECK_EQ(answered.size(), size_t(1));
    CHECK_EQ(answered.as_array().front().as_int(), 2);
}

TEST(a_long_thread_whose_last_page_is_empty_is_still_finished) {
    Bench b;
    board(b, 2);
    b.net.page("https://site.test/topics/1/", topic(comment(1, "一")));
    b.net.page("https://site.test/topics/1/2/", topic(comment(2, "二")));
    b.net.page("https://site.test/topics/1/3/", topic(""));
    const auto spec = watch(kBoard, "forum_web");
    CHECK(!thread(b.run(spec))->find("conversation")->find("complete")->as_bool());
    b.clock += 60;
    const auto rest = b.run(spec);
    CHECK(posts(rest).empty());
    CHECK(thread(rest) != nullptr);  // no new words, yet the thread is now known to be whole
    if (thread(rest)) CHECK(thread(rest)->find("conversation")->find("complete")->as_bool());
}

TEST(a_described_forum_is_reread_only_when_its_list_count_grows) {
    Bench b;
    board(b, 2);
    b.net.page("https://site.test/topics/1/", topic(comment(1, "一", 1) + comment(2, "二")));
    const auto spec = watch(kBoard, "forum_web");
    CHECK_EQ(posts(b.run(spec)).size(), size_t(2));
    b.clock += 700;
    CHECK_EQ(b.run(spec).items.size(), size_t(0));
    const int before = b.net.count("https://site.test/topics/1/");
    b.clock += 700;
    board(b, 3);
    // votes moved too: a vote alone never sends a post again
    b.net.page("https://site.test/topics/1/", topic(comment(1, "一", 99) + comment(2, "二") + comment(3, "三")));
    const auto grown = b.run(spec);
    CHECK_EQ(b.net.count("https://site.test/topics/1/"), before + 1);
    CHECK_EQ(posts(grown).size(), size_t(1));
    CHECK_EQ(posts(grown).front()->str("text"), std::string("三"));
    CHECK_EQ(thread(grown)->integer("version"), 2);
}

TEST(new_threads_on_a_busy_board_leave_room_for_grown_ones) {
    Bench b;
    const auto list = [&](int count, int newest) {
        std::string rows = "<ul>";
        for (int n = newest; n >= 1; --n)
            rows += "<li class='topic'><a href='/topics/" + std::to_string(n) + "/'>t</a><span>" + std::to_string(n == 1 ? count : 1) + "コメント</span></li>";
        b.net.page("https://site.test/new/", rows + "</ul>");
    };
    for (int n = 1; n <= 9; ++n) b.net.page("https://site.test/topics/" + std::to_string(n) + "/", topic(comment(1, "一")));
    const auto spec = watch("max_items_per_run = 2\n" + kBoard, "forum_web");
    list(1, 1);
    b.run(spec);
    list(3, 9);
    b.net.page("https://site.test/topics/1/", topic(comment(1, "一") + comment(2, "二") + comment(3, "三")));
    b.clock += 700;
    const auto r = b.run(spec);
    CHECK_EQ(r.receipt.find("sites")->find("s")->integer("growth_reads"), 1);
    CHECK_EQ(posts(r).size(), size_t(3));  // two on the grown thread, one on a new one
}

TEST(a_json_comment_api_is_a_forum_too) {
    Bench b;
    const std::string site = R"toml(seeds = [{ url = "https://site.test/hot", kind = "list" }]
follow = ['/entry/s/']
item_id_pattern = '/entry/s/(?P<id>.+)$'
[sites.extraction]
timezone = "Asia/Tokyo"
[sites.thread]
format = "json"
comments_url = "https://site.test/api/?url=https%3A%2F%2F{id:query}"
post = "bookmarks"
id = "user"
author = "user"
author_id = "user"
body = "comment"
time = "timestamp"
title = "title"
opening = { body = "title" }
order = "newest_first"
)toml";
    b.net.page("https://site.test/hot", "<a href='/entry/s/news.example.org/a/1'>Story</a>");
    const std::string api = "https://site.test/api/?url=https%3A%2F%2Fnews.example.org%2Fa%2F1";
    b.net.page(api, R"({"title":"港の記事","count":4,"bookmarks":[
        {"user":"c","comment":"three","timestamp":"2026/12/09 18:03","tags":[]},
        {"user":"silent","comment":"","timestamp":"2026/12/09 18:02","tags":[]},
        {"user":"a","comment":"one","timestamp":"2026/12/09 18:01","tags":[]}]})", "application/json");
    const auto spec = watch(site + "\n", "forum_web");
    const auto r = b.run(spec);
    auto read = posts(r);
    CHECK_EQ(read.size(), size_t(3));  // the entry and two remarks; a silent bookmark is not one
    CHECK_EQ(read[0]->str("text"), std::string("港の記事"));
    CHECK_EQ(read[1]->str("text"), std::string("one"));
    CHECK_EQ(read[1]->str("published_at"), std::string("2026-12-09T18:01:00+09:00"));
    CHECK_EQ(read[1]->find("author")->str("id"), std::string("a"));
    CHECK_EQ(read[1]->find("author")->str("scope"), std::string("site.test"));
    CHECK_EQ(read[1]->find("thread")->str("post_kind"), std::string("comment"));
    CHECK_EQ(thread(r)->str("url"), std::string("https://site.test/entry/s/news.example.org/a/1"));
}

TEST(nested_replies_and_cursors_need_no_code) {
    Bench b;
    const auto spec = watch(R"toml(seeds = [{ url = "https://site.test/t/9", kind = "item" }]
item_id_pattern = '/t/(?P<id>\d+)$'
revisit_after_seconds = [1800]
[sites.thread]
format = "json"
comments_url = "https://site.test/c/{id}"
pages = "https://site.test/c/{id}?after={cursor}"
next = "page.after"
post = "data"
nested = "children"
id = "id"
body = "html"
body_html = true
author = "user.name"
time = "at"
)toml", "forum_web");
    b.net.page("https://site.test/c/9", R"({"data":[{"id":11,"html":"<p>Root <b>post</b></p>","user":{"name":"ann"},"at":1796800000,
        "children":[{"id":12,"html":"child","user":{"name":"bo"},"at":1796800060000}]}],"page":{"after":"x/y"}})", "application/json");
    b.net.page("https://site.test/c/9?after=x%2Fy", R"({"data":[{"id":13,"html":"later","user":{"name":"cy"},"at":1796800100}],"page":{"after":null}})", "application/json");
    const auto r = b.run(spec);
    auto read = posts(r);
    CHECK_EQ(read.size(), size_t(3));
    CHECK_EQ(read[0]->str("text"), std::string("Root post"));
    CHECK(!read[0]->str("published_at").empty());
    CHECK_EQ(read[1]->find("thread")->str("parent_id"), std::string("s/9#11"));
    CHECK_EQ(read[1]->str("published_at").substr(0, 16), read[0]->str("published_at").substr(0, 14) + read[1]->str("published_at").substr(14, 2));
    CHECK_EQ(read[2]->str("text"), std::string("later"));
    b.clock += 1900;
    CHECK(b.run(spec).items.empty());
}

TEST(html_replies_nested_in_their_parent_are_linked_and_not_merged) {
    Bench b;
    const auto spec = watch(R"toml(seeds = [{ url = "https://site.test/t/9", kind = "item" }]
[sites.thread]
post = "div.c"
id = { attribute = "id" }
body = "p"
author = "b"
permalink = "a.link"
)toml", "forum_web");
    b.net.page("https://site.test/t/9", "<h1>T</h1><div class='c' id='c1'><b>ann</b><p>root</p><a class='link' href='#c1'>#</a>"
                                        "<div class='c' id='c2'><b>bo</b><p>child</p></div></div>");
    const auto r = b.run(spec);
    auto read = posts(r);
    CHECK_EQ(read.size(), size_t(2));
    CHECK_EQ(read[0]->str("text"), std::string("root"));
    CHECK_EQ(read[1]->str("text"), std::string("child"));
    CHECK_EQ(read[1]->find("author")->str("name"), std::string("bo"));
    CHECK(ends_with(read[1]->find("thread")->str("parent_id"), "#c1"));
}

TEST(a_described_thread_without_posts_waits_for_its_schedule) {
    Bench b;
    board(b, 0);
    b.net.page("https://site.test/topics/1/", topic(""));
    const auto spec = watch(kBoard, "forum_web");
    CHECK(refused(b.run(spec), "thread_has_no_posts"));
    b.clock += 700;
    b.run(spec);
    CHECK_EQ(b.net.count("https://site.test/topics/1/"), 1);
    b.clock += 700;
    board(b, 1);
    b.net.page("https://site.test/topics/1/", topic(comment(1, "最初")));
    const auto r = b.run(spec);
    CHECK_EQ(posts(r).size(), size_t(1));
    CHECK_EQ(thread(r)->integer("version"), 1);
    CHECK_EQ(thread(r)->find("watch")->str("change"), std::string("new"));
}

TEST(thread_settings_explain_what_is_wrong) {
    const std::string head = "seeds = [{ url = \"https://site.test/t/9\", kind = \"item\" }]\n[sites.thread]\n";
    CHECK(refused_because(head + "post = \".c\"\nbody = \"p\"\n", "forum_web").find("own id or number") != std::string::npos);
    CHECK(refused_because(head + "post = \".c\"\nid = \"i\"\n", "forum_web").find("each post's text") != std::string::npos);
    CHECK(refused_because(head + "post = \".c\"\nid = \"i\"\nbody = \"p\"\npages = \"{thread}?p=1\"\n", "forum_web").find("{page}") != std::string::npos);
    CHECK(refused_because(head + "post = \".c\"\nid = \"i\"\nbody = \"p\"\ncomments_url = \"https://other.test/{thread}\"\n", "forum_web").find("one of the site's hosts") != std::string::npos);
    CHECK(refused_because(head + "post = \".c\"\nid = \"i\"\nbody = \"p\"\ncomments_url = \"https://site.test/{topic}\"\n", "forum_web").find("named group") != std::string::npos);
    CHECK(refused_because(head + "post = \".c\"\nid = \"i\"\nbody = \"p\"\nvotes = \".v\"\n", "forum_web").find("not a field") != std::string::npos);
}

// ── try ──

namespace {

struct Tried { int code; std::string said; };

Tried tried(const std::string& site, const std::vector<std::pair<std::string, std::string>>& pages,
            std::vector<std::string> more = {}) {
    const auto dir = temp_dir();
    write_file_atomic(dir + "/site.toml", "schema = \"ghimera.watch/2\"\nwatch_id = \"t\"\ntitle = \"Trial\"\nrecord_source = \"forum_web\"\n"
                                          "schedule = \"0 * * * *\"\n[[sites]]\nsite_id = \"s\"\nhosts = [\"site.test\"]\n" + site);
    std::vector<std::string> arguments{dir + "/site.toml"};
    int n = 0;
    for (const auto& [url, body] : pages) {
        const auto file = dir + "/page" + std::to_string(n++) + ".html";
        write_file_atomic(file, body);
        arguments.insert(arguments.end(), {"--page", url + "=" + file});
    }
    arguments.insert(arguments.end(), more.begin(), more.end());
    std::ostringstream out;
    const int code = try_command(arguments, out);
    return {code, out.str()};
}

bool says(const Tried& t, const std::string& words) { return t.said.find(words) != std::string::npos; }

std::string changed(std::string text, const std::string& from, const std::string& to) { return replace_all(std::move(text), from, to); }

}  // namespace

TEST(try_shows_what_a_forum_config_would_collect) {
    const std::vector<std::pair<std::string, std::string>> pages{
        {"https://site.test/new/", "<ul><li class='topic'><a href='/topics/1/'>離島の港</a><span>2コメント</span></li></ul>"},
        {"https://site.test/topics/1/", topic(comment(1, "港の話", 12) + comment(2, "&gt;&gt;1 賛成"))}};
    const auto good = tried(kBoard, pages);
    CHECK_EQ(good.code, 0);
    CHECK(says(good, "Would collect 1 thread with 2 posts"));
    CHECK(says(good, "2026-12-09 18:02  (no name)  answers 1"));
    CHECK(says(good, "likes 12"));
    const auto rows = tried(changed(kBoard, "li.comment", "li.reply"), pages);
    CHECK_EQ(rows.code, 1);
    CHECK(says(rows, "thread.post (li.reply) matches nothing on https://site.test/topics/1/"));
    const auto time = tried(changed(kBoard, ".info a", ".when"), pages);
    CHECK(says(time, "2 of 2 posts have no time. Check thread.time."));
    CHECK(says(time, "thread.time (.when) matches nothing inside the 2 posts"));
    const auto follow = tried(changed(kBoard, "/topics/\\d+/$", "/threads/\\d+/$"), pages);
    CHECK_EQ(follow.code, 1);
    CHECK(says(follow, "No link on https://site.test/new/ matches follow"));
    CHECK(says(follow, "    https://site.test/topics/1/\n"));
}

TEST(try_explains_a_config_that_cannot_run) {
    CHECK_EQ(tried(changed(kBoard, "body = ", "bodi = "), {}).code, 2);
    CHECK(says(tried(changed(kBoard, "body = ", "bodi = "), {}), "thread.bodi: is not a field here"));
    const auto undecided = tried(kBoard, {});
    CHECK_EQ(undecided.code, 2);
    CHECK(says(undecided, "--decisions FILE"));  // no recorded decision, no fetch: a trial is no exception
    const auto other = tried(kBoard, {{"https://site.test/new/", "<a href='/topics/1/'>x</a>"}}, {"--site", "nobody"});
    CHECK(says(other, "There is no site nobody"));
}

namespace {
struct DiscoveryTrial {
    const std::string root = "https://harbour.example.test", dir = temp_dir();
    std::vector<std::string> files;
    void page(const std::string& path, const std::string& body) {
        const auto file = dir + "/" + std::to_string(files.size()) + (path == "/robots.txt" ? ".txt" : ".html");
        write_file_atomic(file, body);
        files.insert(files.end(), {"--page", root + path + "=" + file});
    }
    Tried run(std::vector<std::string> args) const {
        args.insert(args.end(), files.begin(), files.end());
        std::ostringstream out;
        const int status = try_command(args, out);
        return {status, out.str()};
    }
    Tried discover(const std::string& decision = "") const {
        std::vector<std::string> args{"--discover", "harbour", root + "/"};
        if (!decision.empty()) {
            write_file_atomic(dir + "/decisions.toml", decision);
            args.insert(args.end(), {"--decisions", dir + "/decisions.toml"});
        }
        return run(args);
    }
};
}

TEST(try_discovery_pages_through_excess_declarations_in_stable_order) {
    DiscoveryTrial h;
    std::string content = "<head><title>Harbour</title>";
    for (int i = 166; i >= 100; --i)
        content += "<link rel='alternate' type='application/rss+xml' href='/feed" + std::to_string(i) +
                   "'><link rel='sitemap' href='/map" + std::to_string(i) + "'>";
    h.page("/", content + "</head><body>Harbour sailing schedule</body>");
    h.page("/robots.txt", "User-agent: *\nAllow: /\n");
    const auto first = h.discover();
    const auto next = h.run({"--discover", "harbour", h.root + "/", "--window", "2"});
    CHECK_EQ(first.code, 0);
    CHECK_EQ(next.code, 0);
    for (int i = 100; i <= 166; ++i)
        for (const std::string kind : {"/feed", "/map"}) {
            CHECK_EQ(says(first, kind + std::to_string(i)), i < 164);
            CHECK_EQ(says(next, kind + std::to_string(i)), i >= 164);
        }
    CHECK_THROWS(h.run({"--discover", "harbour", h.root + "/", "--window", "3"}));
}

TEST(try_discovery_extracts_unique_articles_from_one_page_three_feeds_and_a_sitemap) {
    DiscoveryTrial h;
    h.page("/", R"(<html><head><base href="/syndication/"><title>Harbour</title>
        <link rel="alternate" type="application/rss+xml" href="news.xml">
        <link rel="ALTERNATE" type="application/atom+xml; charset=utf-8" href="updates.xml">
        <link rel="alternate" type="application/feed+json" href="news.json">
        <link rel="alternate" type="application/rss+xml" href="/syndication/news.xml">
        <link rel="alternate" type="application/rss+xml" href="https://other.example.test/external">
        <link rel="alternate" type="application/rss+xml" href="http://harbour.example.test/insecure">
        <link rel="alternate" type="application/rss+xml" href="/feed?token=private">
        <link rel="alternate" type="application/rss+xml" href="https://user:secret@harbour.example.test/feed">
        </head><body><a href="/quay">The quay</a></body></html>)");
    h.page("/robots.txt", "User-agent: *\nAllow: /\nsItemAP: https://harbour.example.test/map.xml # seasonal\n"
                          "Sitemap: https://other.example.test/wrong.xml\n");
    const auto draft = h.discover();
    CHECK_EQ(draft.code, 0);
    CHECK_EQ(draft.said, h.discover().said);
    const auto catalog = json::parse(draft.said);
    CHECK(!catalog.find("profiles")->find("monitor")->find("enabled")->as_bool());
    const auto& site = *catalog.find("sites")->find("harbour");
    CHECK_EQ(site.find("seeds")->size(), size_t(5));
    CHECK_EQ(site.integer("max_pages_per_run"), 8);
    for (const auto* leak : {"private", "secret", "insecure", "other.example.test"}) CHECK(!says(draft, leak));
    h.page("/syndication/news.xml", R"(<rss><channel><item><link>https://harbour.example.test/bridge</link></item>
        <item><link>https://harbour.example.test/quay</link></item></channel></rss>)");
    h.page("/syndication/updates.xml", R"(<feed xmlns="http://www.w3.org/2005/Atom"><entry>
        <link href="https://harbour.example.test/rail"/></entry></feed>)");
    h.page("/syndication/news.json", R"({"version":"https://jsonfeed.org/version/1.1","items":[{"url":"/ferry"}]})");
    h.page("/map.xml", R"(<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">
        <url><loc>https://harbour.example.test/dock</loc></url></urlset>)");
    std::set<std::string> wanted;
    for (std::string name : {"quay", "bridge", "rail", "ferry", "dock"}) {
        wanted.insert(h.root + "/" + name);
        h.page("/" + name, "<title>Harbour " + name + "</title><article>The " + name +
               " opens tomorrow morning after a year of construction. Visitors are welcome.</article>");
    }
    auto shared = catalog;
    auto& modes = *shared.find("profiles");
    modes.set("collect", json::parse(R"({"mode":"mission","sites":["harbour"],"record_source":"web_news",
        "limits":{"max_requests":20,"max_seconds":120}})"));
    modes.set("investigate", json::parse(R"({"mode":"research","sites":["harbour"],"record_source":"web_news",
        "intent":"Read every harbour article","limits":{"max_questions":2,"max_queries_per_round":2,"max_pages_per_round":10}})"));
    const auto compiled = profiles::compile(shared);
    CHECK_EQ(compiled.plans.size(), 3U);
    for (const auto& [_, plan] : compiled.plans) CHECK(plan.spec.sites.front().robots.crawl_delay);
    CHECK(*compiled.plans.at("investigate").research.find("profiles")->as_array().front()
               .find("native_reader")->find("site") == site);
    shared.find("sites")->find("harbour")->find("robots")->set("mode", "honor");
    CHECK_THROWS(profiles::compile(shared));
    write_file_atomic(h.dir + "/catalog.json", draft.said);
    const auto preview = h.run({h.dir + "/catalog.json", "--profile", "monitor", "--json", "--items", "10", "--pages", "8"});
    CHECK_EQ(preview.code, 0);
    const auto data = json::parse(preview.said);
    CHECK_EQ(data.find("refusals")->size(), size_t(0));
    for (const auto& item : data.find("items")->as_array()) {
        CHECK_EQ(wanted.erase(item.str("url")), size_t(1));
        CHECK(item.str("text").find("opens tomorrow") != std::string::npos);
    }
    CHECK(wanted.empty());
}

TEST(try_discovery_inherits_recorded_rude_mode_and_preserves_explicit_denials) {
    const std::string decision = R"(schema = "ghimera.decisions/1"
[robots]
mode = "recorded_override"
decision_id = "synthetic-owner"
decided_by = "owner"
reason = "Synthetic fixture"
rulings = ["synthetic"]
[[decision]]
id = "trial"
hosts = ["harbour.example.test"]
sources = ["web_news"]
decision = "collect"
)";
    const auto obey = decision + "robots = \"obey\"\n";
    DiscoveryTrial h;
    h.page("/", R"(<link rel="sitemap" href="/map.xml"><title>News</title><a href="/a">A</a>)");
    h.page("/robots.txt", "User-agent: *\nDisallow: /map.xml\n");
    const auto standard = h.discover(decision);
    CHECK_EQ(standard.code, 0);
    CHECK(says(standard, "/map.xml"));
    CHECK(!says(standard, "synthetic-owner") && !says(standard, "override"));
    CHECK(!says(h.discover(obey), "/map.xml"));
    CHECK(!says(h.discover(), "/map.xml"));
    CHECK(says(h.discover(changed(decision, "collect", "refuse")), "terms_refused"));
    CHECK(says(h.discover(changed(decision, "web_news", "another")), "terms_undecided"));
    DiscoveryTrial closed;
    closed.page("/", "<title>Harbour</title><article>Port report</article>");
    closed.page("/robots.txt", "User-agent: *\nDisallow: /\n");
    CHECK_EQ(closed.discover(decision).code, 0);
    CHECK(says(closed.discover(obey), "robots_disallowed"));
    for (const auto* wall : {"<div class='cf-turnstile'></div>", "<form>Sign in to continue<input type='password'></form>",
                            "<p>Subscribe to continue reading</p>"}) {
        DiscoveryTrial held;
        held.page("/", wall);
        CHECK(says(held.discover(decision), "blocked"));
    }
    DiscoveryTrial dynamic;
    dynamic.page("/", "<a href='/report?edition=morning'>Report</a>");
    const auto listing = dynamic.discover();
    CHECK(says(listing, R"("kind":"list")"));
    CHECK(!says(listing, "edition"));
    DiscoveryTrial article;
    article.page("/", "<meta property='og:type' content='article'><article>Report<a href='/more'>More</a></article>");
    CHECK(says(article.discover(), R"("kind":"item")"));
    DiscoveryTrial live;
    CHECK_EQ(live.discover().code, 2);
    CHECK_THROWS(live.run({"--discover", "harbour", live.root + "/?secret=1"}));
    CHECK_THROWS(live.run({"--discover", "harbour", "https://user:pw@harbour.example.test/"}));
}
