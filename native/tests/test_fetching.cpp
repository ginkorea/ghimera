// How pages are reached: redirects, sessions, limits, robots, pace, Tor, conditional requests,
// JSON APIs and feeds kept as documents. The fake network follows redirects as curl does and
// notes every address it is asked for, so a test can say that a host was never contacted.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <thread>

#include "documents.hpp"
#include "fetch.hpp"
#include "item.hpp"
#include "listing.hpp"
#include "made_documents.hpp"
#include "media.hpp"
#include "pace.hpp"
#include "pdfium.hpp"
#include "policy.hpp"
#include "raster.hpp"
#include "runner.hpp"
#include "sink.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "tor.hpp"
#include "try.hpp"
#include "url.hpp"
#include "util.hpp"
#include "worker.hpp"

using namespace ghn;

std::string temp_dir();

namespace {

struct Web : Transport {
    std::map<std::string, Response> pages;
    std::vector<FetchRequest> requests;
    std::vector<std::string> contacted;
    std::vector<std::string> failing;  // addresses that do not answer
    Response get(const FetchRequest& req) override {
        requests.push_back(req);
        std::vector<std::string> hops;
        for (std::string at = req.url;;) {
            contacted.push_back(at);
            if (std::find(failing.begin(), failing.end(), at) != failing.end()) throw FetchError("curl: could not connect");
            Response r;
            if (auto it = pages.find(at); it != pages.end()) r = it->second;
            else { r.status = 404; r.headers["content-type"] = "text/html"; }
            const auto next = redirect_status(r.status) ? url_join(at, r.header("location")) : "";
            if (!next.empty() && req.follow_redirects && (!req.follow_to || req.follow_to(next))) {
                if (req.allow_redirect && !req.allow_redirect(next)) throw FetchError("guard: redirect is outside the acquisition scope");
                hops.push_back(at);
                if (hops.size() > static_cast<size_t>(req.max_redirects)) throw FetchError("redirects: too many");
                at = next;
                continue;
            }
            r.url = req.url;
            r.final_url = at;
            r.hops = hops;
            r.bytes = r.body.size();
            if (req.output) { std::fwrite(r.body.data(), 1, r.body.size(), req.output); std::fflush(req.output); }
            return r;
        }
    }
    std::string impersonation(const std::string&) const override { return "none"; }
    Response& page(const std::string& url, const std::string& body, const std::string& type = "text/html; charset=utf-8", int status = 200) {
        Response r;
        r.status = status;
        r.headers["content-type"] = type;
        r.body = body;
        return pages[url] = r;
    }
    void move(const std::string& from, const std::string& to) { page(from, "", "text/html", 302).headers["location"] = to; }
    int count(const std::string& url) const { return static_cast<int>(std::count(contacted.begin(), contacted.end(), url)); }
    bool asked(const std::string& start) const {
        return std::any_of(contacted.begin(), contacted.end(), [&](const auto& url) { return starts_with(url, start); });
    }
    const FetchRequest* last(const std::string& url) const {
        for (auto it = requests.rbegin(); it != requests.rend(); ++it) if (it->url == url) return &*it;
        return nullptr;
    }
};

const std::string kFixtures = GHN_FIXTURES;
const std::string kOnion = "2gzyxa5ihm7nsggfxnu52rck2vv4rvmdlkiu3zzui5du4xyclen53wid.onion";

struct Desk {
    std::string dir = temp_dir();
    double clock = 1796808000.0;  // 2026-12-09T09:20:00Z
    State state{dir + "/state", true};
    std::vector<double> waits;
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { waits.push_back(s); clock += s; }, 11, 1e9};
    Decisions decisions;
    Web web;
    RunnerOptions options;
    explicit Desk(const std::string& robots = "obey") {
        decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"test.fetching\"\n"
                            "sources = [\"forum_web\", \"outlet_fetch\", \"web_news\"]\n"
                            "hosts = [\"site.test\", \"files.test\", \"" + kOnion + "\"]\ndecision = \"collect\"\nrobots = \"" + robots + "\"\n"
                            "robots_override_decision = \"d-test\"\n");
        web.page("https://site.test/robots.txt", "", "text/plain", 404);
        options.egress = "node";
        options.robots = std::make_shared<RobotsCache>();
    }
    RunResult run(const Spec& spec) {
        Runner runner(web, state, pacer, decisions, options);
        auto result = runner.run(spec, utc_stamp(clock));
        for (const auto& item : result.items) check_item(item);
        return result;
    }
    double longest_wait() const { return waits.empty() ? 0 : *std::max_element(waits.begin(), waits.end()); }
};

Spec watch(const std::string& site, const std::string& hosts = "\"site.test\"", const std::string& top = "") {
    return load_spec_toml("schema = \"ghimera.watch/2\"\nwatch_id = \"f\"\ntitle = \"F\"\nrecord_source = \"outlet_fetch\"\n"
                          "schedule = \"*/30 * * * *\"\n" + top + "[[sites]]\nsite_id = \"s\"\nhosts = [" + hosts + "]\n" + site);
}

std::string refused_because(const std::string& site, const std::string& hosts = "\"site.test\"", const std::string& top = "") {
    try { watch(site, hosts, top); } catch (const SpecError& e) { return e.what(); }
    return "";
}

std::string why(const RunResult& r, const std::string& reason) {
    for (const auto& x : r.receipt.find("refusals")->as_array()) if (x.str("reason") == reason) return x.str("detail") + " ";
    return "";
}

std::string article(const std::string& title, const std::string& text) {
    return "<html><head><title>" + title + "</title></head><body><h1>" + title + "</h1><article><p>" + text + "</p></article></body></html>";
}

const std::string kItem = "seeds = [{ url = \"https://site.test/a\", kind = \"item\" }]\n";
const std::string kList = "seeds = [{ url = \"https://site.test/\", kind = \"list\" }]\nfollow = ['/news/\\d+$']\n";
const std::string kBoth = "\"site.test\", \"files.test\"";

}  // namespace

// ── redirects ──

TEST(a_redirect_off_the_list_is_never_contacted) {
    Desk d;
    d.web.move("https://site.test/a", "https://elsewhere.test/a");
    d.web.page("https://elsewhere.test/a", article("Elsewhere", "Not ours."));
    const auto r = d.run(watch(kItem));
    CHECK_EQ(r.items.size(), size_t(0));
    CHECK(!d.web.asked("https://elsewhere.test"));
    CHECK(why(r, "out_of_scope").find("https://elsewhere.test/a") != std::string::npos);
    // The same for robots.txt itself: what it says is not known, so nothing else is asked for.
    Desk moved;
    moved.web.move("https://site.test/robots.txt", "https://elsewhere.test/robots.txt");
    moved.web.page("https://site.test/a", article("One", "Text."));
    const auto held = moved.run(watch(kItem));
    CHECK(!moved.web.asked("https://elsewhere.test"));
    CHECK_EQ(moved.web.count("https://site.test/a"), 0);
    CHECK(why(held, "robots_wait").find("elsewhere.test") != std::string::npos);
}

TEST(a_redirect_to_another_listed_host_reads_that_hosts_robots_first) {
    const auto spec = watch(kItem, kBoth);
    Desk d;
    d.web.move("https://site.test/a", "https://files.test/private/a");
    d.web.page("https://files.test/private/a", article("Private", "Robots says no."));
    d.web.page("https://files.test/robots.txt", "User-agent: *\nDisallow: /private/\n", "text/plain");
    const auto r = d.run(spec);
    CHECK_EQ(r.items.size(), size_t(0));
    CHECK_EQ(d.web.count("https://files.test/robots.txt"), 1);
    CHECK_EQ(d.web.count("https://files.test/private/a"), 0);
    CHECK(!why(r, "robots_disallowed").empty());

    Desk open;
    open.web.move("https://site.test/a", "https://files.test/public/a");
    open.web.page("https://files.test/public/a", article("Public", "Robots says yes."));
    const auto ok = open.run(spec);
    CHECK_EQ(ok.items.size(), size_t(1));
    const auto& http = *ok.items.front().find("provider_record")->find("http");
    CHECK_EQ(http.str("request_url"), std::string("https://site.test/a"));
    CHECK_EQ(http.str("final_url"), std::string("https://files.test/public/a"));
    CHECK_EQ(http.find("hops")->as_array().size(), size_t(1));
    CHECK_EQ(open.web.count("https://files.test/robots.txt"), 1);

    Desk undecided;
    undecided.decisions = Decisions();
    undecided.decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"one\"\nsources = [\"outlet_fetch\"]\n"
                                  "hosts = [\"site.test\"]\ndecision = \"collect\"\nrobots = \"obey\"\n");
    undecided.web.move("https://site.test/a", "https://files.test/public/a");
    CHECK(!why(undecided.run(spec), "terms_undecided").empty());
    CHECK(!undecided.web.asked("https://files.test"));
}

TEST(a_redirect_within_the_site_is_followed_at_once_unless_robots_refuses_it) {
    Desk d;
    d.web.page("https://site.test/robots.txt", "User-agent: *\nDisallow: /hidden/\n", "text/plain");
    d.web.move("https://site.test/a", "/b");
    d.web.page("https://site.test/b", article("Moved", "Same site."));
    const auto r = d.run(watch(kItem));
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK_EQ(r.items.front().find("watch")->str("final_url"), std::string("https://site.test/b"));
    CHECK_EQ(d.web.requests.size(), size_t(2));  // robots.txt, and the page with its redirect in one turn
    Desk hidden;
    hidden.web.pages = d.web.pages;
    hidden.web.move("https://site.test/a", "/hidden/b");
    CHECK(!why(hidden.run(watch(kItem)), "robots_disallowed").empty());
    CHECK_EQ(hidden.web.count("https://site.test/hidden/b"), 0);
    Desk circle;
    circle.web.move("https://site.test/a", "https://files.test/a");
    circle.web.move("https://files.test/a", "https://site.test/a");
    CHECK(!why(circle.run(watch(kItem, kBoth)), "redirect_out_of_scope").empty());
    CHECK(circle.web.contacted.size() < 12);
}

namespace {

// One local HTTP server that answers each connection from `answers`, by path.
struct Server {
    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    int port = 0;
    std::vector<std::string> seen;
    std::thread thread;
    explicit Server(std::map<std::string, std::string> answers) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(listener, 8);
        socklen_t size = sizeof address;
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        thread = std::thread([this, answers = std::move(answers)] {
            for (;;) {
                const int c = ::accept(listener, nullptr, nullptr);
                if (c < 0) return;
                std::string request;
                char block[2048];
                while (request.find("\r\n\r\n") == std::string::npos) {
                    const auto n = ::recv(c, block, sizeof block, 0);
                    if (n <= 0) break;
                    request.append(block, static_cast<size_t>(n));
                }
                seen.push_back(request);
                const auto path = request.substr(4, request.find(' ', 4) - 4);
                const auto found = answers.find(path);
                const auto answer = found == answers.end() ? std::string("HTTP/1.1 404 No\r\nContent-Length: 0\r\nConnection: close\r\n\r\n") : found->second;
                ::send(c, answer.data(), answer.size(), MSG_NOSIGNAL);
                ::close(c);
            }
        });
    }
    ~Server() {
        ::shutdown(listener, SHUT_RDWR);
        thread.join();
        ::close(listener);
    }
    std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port) + path; }
};

std::string answer(const std::string& headers, const std::string& body, const std::string& status = "200 OK") {
    return "HTTP/1.1 " + status + "\r\n" + headers + "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

}  // namespace

TEST(curl_hands_back_a_redirect_it_may_not_follow) {
    Server server({{"/a", answer("Location: /b\r\n", "", "302 Found")}, {"/b", answer("Content-Type: text/html\r\n", "here")}});
    CurlTransport curl;
    curl.allow_private_for_tests(true);
    FetchRequest request;
    request.url = server.url("/a");
    request.timeout = 5;
    request.follow_to = [](const std::string&) { return false; };
    const auto held = curl.get(request);
    CHECK_EQ(held.status, 302);
    CHECK_EQ(held.final_url, server.url("/a"));
    request.follow_to = [&](const std::string& target) { return target == server.url("/b"); };
    const auto followed = curl.get(request);
    CHECK_EQ(followed.body, std::string("here"));
    CHECK_EQ(followed.hops.size(), size_t(1));
}

// ── a wall that appears only after scripts have run ──

TEST(a_login_that_appears_after_rendering_is_a_block_not_an_article) {
    Desk d;
    Worker worker({"python3", kFixtures + "/fetch_worker.py"}, 20);
    d.options.worker = &worker;
    d.web.page("https://site.test/a", article("Shell", "This becomes a login."));
    d.web.page("https://site.test/b", article("Open", "Text."));
    const auto spec = watch("render_html = true\nseeds = [{ url = \"https://site.test/a\", kind = \"item\" }, { url = \"https://site.test/b\", kind = \"item\" }]\n");
    const auto r = d.run(spec);
    CHECK_EQ(r.items.size(), size_t(0));
    CHECK(why(r, "blocked").find("login_wall") != std::string::npos);
    CHECK(why(r, "extraction_failed").empty());
    CHECK_EQ(d.web.count("https://site.test/b"), 0);  // the host is left alone
    d.clock += 22000;
    d.web.page("https://site.test/a", article("Open now", "Text."));
    CHECK_EQ(d.run(spec).items.size(), size_t(2));
    Desk list;
    list.options.worker = &worker;
    list.web.page("https://site.test/", "<p>becomes a login</p><a href='/news/1'>One</a>");
    CHECK(!why(list.run(watch("render_html = true\n" + kList)), "blocked").empty());
}

// ── a signed-in session ──

namespace {

std::string session(const std::string& headers, const std::string& more = "") {
    return "[sites.session]\nreason = \"G's own subscription\"\n" + more + "headers = [" + headers + "]\n";
}

std::vector<std::string> sent(const Web& web, const std::string& url) {
    std::vector<std::string> out;
    if (const auto* request = web.last(url)) for (const auto& c : request->credentials) out.push_back(c.name + "=" + c.value);
    return out;
}

const std::string kCookie = "{ name = \"Cookie\", env = \"FETCHING_COOKIE\" }";

}  // namespace

TEST(a_session_never_goes_over_plain_http_unless_the_site_says_so) {
    ::setenv("FETCHING_COOKIE", "sid=secret-value", 1);
    Desk d;
    d.web.page("https://site.test/", "<a href='http://site.test/news/1'>One</a><a href='https://site.test/news/2'>Two</a>");
    d.web.page("http://site.test/news/1", article("One", "Plain."));
    d.web.page("https://site.test/news/2", article("Two", "Safe."));
    CHECK_EQ(d.run(watch(kList + session(kCookie))).items.size(), size_t(2));
    CHECK(sent(d.web, "http://site.test/news/1").empty());
    CHECK_EQ(sent(d.web, "https://site.test/news/2").size(), size_t(1));
    Desk open;
    open.web.pages = d.web.pages;
    open.run(watch(kList + session(kCookie, "allow_http = true\n")));
    CHECK_EQ(sent(open.web, "http://site.test/news/1").size(), size_t(1));
    // A site read over plain http would never be signed in: said when the file is checked.
    CHECK(refused_because("seeds = [{ url = \"http://site.test/a\", kind = \"item\" }]\n" + session(kCookie)).find("allow_http") != std::string::npos);
}

TEST(each_session_header_belongs_to_the_hosts_and_paths_it_names) {
    ::setenv("FETCHING_ONE", "one", 1);
    ::setenv("FETCHING_TWO", "two", 1);
    const std::string two = "{ name = \"Authorization\", env = \"FETCHING_ONE\", hosts = [\"site.test\"], paths = [\"/news\"] }, "
                            "{ name = \"Authorization\", env = \"FETCHING_TWO\", hosts = [\"files.test\"] }";
    Desk d;
    d.web.page("https://site.test/", "<a href='/news/1'>One</a><a href='https://files.test/news/2'>Two</a>");
    d.web.page("https://site.test/news/1", article("One", "First."));
    d.web.page("https://files.test/news/2", article("Two", "Second."));
    const auto r = d.run(watch(kList + session(two), kBoth));
    CHECK_EQ(r.items.size(), size_t(2));
    CHECK_EQ(join(sent(d.web, "https://site.test/news/1"), ","), std::string("authorization=one"));
    CHECK_EQ(join(sent(d.web, "https://files.test/news/2"), ","), std::string("authorization=two"));
    const auto* used = r.items.front().find("provider_record")->find("session");
    CHECK(used && used->as_array().front().as_string() == "authorization");
    CHECK(json::dump(r.items.front()).find("\"one\"") == std::string::npos);
    // The secret of one host is no reason to stop reading the other.
    ::unsetenv("FETCHING_TWO");
    Desk half;
    half.web.pages = d.web.pages;
    const auto rest = half.run(watch(kList + session(two), kBoth));
    CHECK_EQ(rest.items.size(), size_t(1));
    CHECK(why(rest, "session_unavailable").find("FETCHING_TWO") != std::string::npos);
    CHECK(refused_because(kList + session("{ name = \"cookie\", env = \"A\", hosts = [\"files.test\"] }")).find("one of the site's hosts") != std::string::npos);
    CHECK(refused_because(kList + session("{ name = \"cookie\", env = \"A\" }, { name = \"cookie\", env = \"B\", paths = [\"/x\"] }")).find("repeats") != std::string::npos);
}

TEST(a_session_reaches_a_rendered_sites_own_pages) {
    ::setenv("FETCHING_COOKIE", "sid=secret-value", 1);
    Desk d;
    Worker worker({"python3", kFixtures + "/fetch_worker.py"}, 20);
    d.options.worker = &worker;
    d.web.page("https://site.test/a", article("One", "For members."));
    CHECK_EQ(d.run(watch("render_html = true\n" + kItem + session(kCookie))).items.size(), size_t(1));
    CHECK_EQ(sent(d.web, "https://site.test/a").size(), size_t(1));
}

TEST(a_session_reaches_the_pictures_of_its_own_hosts_only) {
    ::setenv("FETCHING_COOKIE", "sid=secret-value", 1);
    Desk d;
    const auto spec = watch(kItem + "media = { capture = true, kinds = [\"image\"], hosts = [\"files.test\"] }\n" + session(kCookie));
    d.web.page("https://site.test/a", "<h1>One</h1><article><p>Text.</p><img src='/p/1.jpg'><img src='https://files.test/2.jpg'></article>");
    for (const char* url : {"https://site.test/p/1.jpg", "https://files.test/2.jpg"}) d.web.page(url, "x", "image/jpeg");
    const auto first = d.run(spec);
    CHECK_EQ(first.items.size(), size_t(1));
    const auto& pending = first.receipt.find("media_pending")->as_array().front();
    write_file_atomic(d.dir + "/admissions", "{\"schema\":\"ghimera.media-admissions/1\",\"expires_at\":\"2099-01-01T00:00:00Z\",\"entries\":[{\"source\":\"outlet_fetch\",\"item_id\":\"" +
                      pending.str("item_id") + "\",\"content_sha256\":\"" + pending.str("content_sha256") + "\",\"decision\":\"allow\"}]}");
    ::chmod((d.dir + "/admissions").c_str(), 0600);
    const MediaAdmissions admissions(d.dir + "/admissions");
    DirectoryStore store(d.dir + "/media");
    d.options.media_admissions = &admissions;
    d.options.media_store = &store;
    d.options.media_spool_directory = d.dir;
    d.clock += 1800;
    d.run(spec);
    CHECK_EQ(sent(d.web, "https://site.test/p/1.jpg").size(), size_t(1));
    CHECK_EQ(d.web.count("https://files.test/2.jpg"), 1);
    CHECK(sent(d.web, "https://files.test/2.jpg").empty());
}

// ── who the collector says it is ──

TEST(an_unknown_impersonation_profile_is_refused) {
    CHECK(refused_because(kItem, "\"site.test\"", "impersonation_profile = \"chrome9000\"\n").find("chrome9000") != std::string::npos);
    CHECK_EQ(watch(kItem, "\"site.test\"", "impersonation_profile = \"firefox147\"\n").impersonation_profile, std::string("firefox147"));
}

TEST(a_site_can_choose_its_own_user_agent) {
    const auto spec = watch(kItem, "\"site.test\"", "user_agent = \"ResearchReader/2 (+https://example.org/reader)\"\n");
    Desk d;
    d.web.page("https://site.test/a", article("One", "Text."));
    const auto r = d.run(spec);
    CHECK_EQ(d.web.last("https://site.test/robots.txt")->user_agent, std::string("ResearchReader/2 (+https://example.org/reader)"));
    CHECK_EQ(r.items.front().find("provenance")->str("user_agent"), std::string("ResearchReader/2 (+https://example.org/reader)"));
    CHECK_EQ(watch("user_agent = \"Mine/1\"\n" + kItem, "\"site.test\"", "user_agent = \"All/1\"\n").sites.front().user_agent, std::string("Mine/1"));
    CHECK(refused_because("user_agent = \"me@example.org\"\n" + kItem).find("no e-mail") != std::string::npos);
    CHECK(!refused_because("user_agent = \"a\\nCookie: b\"\n" + kItem).empty());
    Server server({{"/a", answer("Content-Type: text/html\r\n", "ok")}});
    CurlTransport curl;
    curl.allow_private_for_tests(true);
    FetchRequest request;
    request.url = server.url("/a");
    request.user_agent = "Mine/1";
    curl.get(request);
    CHECK(server.seen.front().find("User-Agent: Mine/1\r\n") != std::string::npos);
    CHECK(server.seen.front().find("Mozilla") == std::string::npos);
}

// ── limits ──

TEST(headers_kinds_of_file_and_ports_have_limits) {
    Server server({{"/a", answer("Content-Type: text/html\r\nX-Long: " + std::string(3000, 'x') + "\r\n", "ok")}});
    CurlTransport curl;
    curl.allow_private_for_tests(true);
    FetchRequest request;
    request.url = server.url("/a");
    CHECK_EQ(curl.get(request).status, 200);
    request.max_header_bytes = 1024;
    std::string said;
    try { curl.get(request); } catch (const FetchError& e) { said = e.what(); }
    CHECK_EQ(said, std::string("guard: the response headers are over 1024 bytes"));
    CHECK_EQ(watch(kItem, "\"site.test\"", "max_header_bytes = 4096\n").max_header_bytes, 4096LL);

    Desk d;
    d.web.page("https://site.test/", "<a href='/news/1'>One</a><a href='/news/2'>Two</a>");
    d.web.page("https://site.test/news/1", article("One", "Text."));
    d.web.page("https://site.test/news/2", "PK zipped", "application/zip");
    const auto spec = watch(kList + "content_types = [\"text/html\"]\n");
    const auto r = d.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    CHECK(why(r, "content_type_unwanted").find("application/zip") != std::string::npos);
    d.clock += 1800;
    d.run(spec);
    CHECK_EQ(d.web.count("https://site.test/news/2"), 1);  // remembered, not asked for again

    Desk p;
    p.web.page("https://site.test/", "<a href='https://site.test:8443/news/1'>One</a>");
    CHECK(!why(p.run(watch(kList + "ports = [443]\n")), "port_not_allowed").empty());
    CHECK(!p.web.asked("https://site.test:8443"));
    CHECK(refused_because("ports = [8443]\n" + kItem).find("leaves out the port") != std::string::npos);
}

TEST(a_declared_test_server_is_the_only_private_address_and_then_the_only_address) {
    Server server({{"/a", answer("Content-Type: text/html\r\n", "local")}});
    CurlTransport curl;
    FetchRequest request;
    request.url = server.url("/a");
    CHECK_THROWS(curl.get(request));
    curl.declare_test_server("127.0.0.1:" + std::to_string(server.port));
    CHECK_EQ(curl.get(request).body, std::string("local"));
    request.url = "http://127.0.0.1:1/";
    std::string said;
    try { curl.get(request); } catch (const FetchError& e) { said = e.what(); }
    CHECK(said.find("not the declared test server") != std::string::npos);
    for (const char* bad : {"localhost:80", "127.0.0.1", "127.0.0.1:0", "127.0.0.1:99999"}) CHECK_THROWS(curl.declare_test_server(bad));
}

// ── robots.txt ──

TEST(a_sites_robots_reading_can_be_chosen) {
    const auto run = [](const std::string& setting, const std::string& robots, int status, const std::string& posture = "obey") {
        Desk d(posture);
        d.web.page("https://site.test/robots.txt", robots, "text/plain", status);
        d.web.page("https://site.test/a", article("One", "Text."));
        const auto r = d.run(watch(kItem + setting));
        return std::pair{r.items.size(), why(r, "robots_disallowed")};
    };
    CHECK_EQ(run("", "no", 403).first, size_t(1));  // as before: a refused robots.txt is no rules
    const auto closed = run("robots = { when_refused = \"closed\" }\n", "no", 403);
    CHECK_EQ(closed.first, size_t(0));
    CHECK(closed.second.find("HTTP 403") != std::string::npos);
    CHECK_EQ(run("robots = { when_refused = \"closed\" }\n", "no", 401).first, size_t(0));
    CHECK_EQ(run("robots = { when_refused = \"closed\" }\n", "no", 404).first, size_t(1));
    CHECK_EQ(run("robots = { when_refused = \"closed\" }\n", "no", 403, "owner_override").first, size_t(1));
    const std::string named = "User-agent: NewsReader\nDisallow: /\n\nUser-agent: *\nDisallow:\n";
    CHECK_EQ(run("", named, 200).first, size_t(1));
    CHECK_EQ(run("robots = { name = \"NewsReader\" }\n", named, 200).first, size_t(0));
    CHECK(refused_because(kItem + "robots = { name = \"News Reader/2\" }\n").find("robots.name") != std::string::npos);
}

TEST(robots_answers_are_kept_as_long_as_asked) {
    const auto reads = [](const std::string& setting) {
        Desk d;
        d.web.page("https://site.test/a", article("One", "Text."));
        const auto spec = watch(kItem + setting);
        d.run(spec);
        d.clock += 1800;
        d.run(spec);
        return d.web.count("https://site.test/robots.txt");
    };
    CHECK_EQ(reads(""), 1);
    CHECK_EQ(reads("robots = { cache_seconds = 600 }\n"), 2);
}

TEST(a_request_rate_is_a_delay_too) {
    CHECK_EQ(RobotsRules::parse("User-agent: *\nRequest-rate: 1/20\n").crawl_delay(), 20.0);
    CHECK_EQ(RobotsRules::parse("User-agent: *\nRequest-rate: 2/5m\nCrawl-delay: 10\n").crawl_delay(), 150.0);
    CHECK_EQ(RobotsRules::parse("User-agent: *\nRequest-rate: 1/10s 0600-0845\nCrawl-delay: 30\n").crawl_delay(), 30.0);
    CHECK_EQ(RobotsRules::parse("User-agent: *\nRequest-rate: 0/10\nRequest-rate: often\n").crawl_delay(), 0.0);
    Desk d;
    d.web.page("https://site.test/robots.txt", "User-agent: *\nRequest-rate: 1/40s\n", "text/plain");
    d.web.page("https://site.test/", "<a href='/news/1'>One</a>");
    d.web.page("https://site.test/news/1", article("One", "a"));
    d.run(watch(kList + "robots = { crawl_delay = true }\n"));
    CHECK(d.longest_wait() >= 35);
}

TEST(try_says_when_robots_could_not_be_read) {
    const auto dir = temp_dir();
    const auto page = [&](const std::string& name, const std::string& body) { write_file_atomic(dir + "/" + name, body); return dir + "/" + name; };
    page("spec.toml", "schema = \"ghimera.watch/2\"\nwatch_id = \"f\"\ntitle = \"F\"\nrecord_source = \"outlet_fetch\"\n"
                      "schedule = \"*/30 * * * *\"\n[[sites]]\nsite_id = \"s\"\nhosts = [\"site.test\"]\n" + kItem);
    make_dirs(dir + "/saved/bodies", 0700);
    page("saved/bodies/a", article("One", "Text enough to look like a page that someone wrote for a reader to read, with a date of 2026-12-08."));
    page("saved/bodies/r", "<p>no</p>");
    page("saved/index.jsonl", R"({"url":"https://site.test/a","status":200,"body":"a","headers":{"content-type":"text/html"}}
{"url":"https://site.test/robots.txt","status":403,"body":"r","headers":{"content-type":"text/plain"}}
)");
    std::ostringstream out;
    try_command({dir + "/spec.toml", "--replay", dir + "/saved"}, out);
    CHECK(out.str().find("robots.txt could not be read (HTTP 403)") != std::string::npos);
    CHECK(out.str().find("when_refused") != std::string::npos);
}

// ── pace ──

TEST(a_failed_request_waits_longer_each_time) {
    const auto spec = watch(kItem, "\"site.test\"", "[pace]\nmin_delay_seconds = 1\nmax_delay_seconds = 1\nmax_retries = 3\nretry_backoff_seconds = 20\nretry_jitter_seconds = 5\n");
    Desk d;
    d.web.page("https://site.test/a", "", "text/html", 500);
    d.run(spec);
    CHECK_EQ(d.web.count("https://site.test/a"), 4);
    std::vector<double> long_waits;
    for (double w : d.waits) if (w > 10) long_waits.push_back(w);
    CHECK_EQ(long_waits.size(), size_t(3));
    for (size_t i = 0; i < long_waits.size(); ++i) {
        const double base = 20.0 * (1 << i);
        CHECK(long_waits[i] >= base && long_waits[i] <= base + 5);
    }
    CHECK(long_waits[0] != 20.0);
    Desk down;
    down.web.failing = {"https://site.test/a"};
    down.run(spec);
    CHECK(down.longest_wait() >= 80);
    Desk plain;
    plain.web.pages = d.web.pages;
    plain.run(watch(kItem));
    CHECK(plain.longest_wait() <= 9);
}

TEST(a_throttled_host_backs_off_by_the_chosen_factor) {
    const auto longest = [](const std::string& setting) {
        Desk d;
        d.web.page("https://site.test/a", "", "text/html", 429);
        d.run(watch(kItem, "\"site.test\"", "[pace]\n" + setting));
        return d.longest_wait();
    };
    CHECK_EQ(longest(""), 120.0);
    CHECK_EQ(longest("backoff_multiplier = 4\n"), 240.0);
}

TEST(an_overall_rate_spaces_requests_to_different_hosts) {
    Desk d;
    d.pacer.limit_rate(0.1);
    const Pace pace;
    const double start = d.clock;
    for (const char* host : {"a.test", "b.test", "c.test"}) Pacer::Slot slot(d.pacer, host, pace);
    CHECK_EQ(d.clock - start, 20.0);
}

TEST(a_host_can_be_asked_for_several_pages_at_once) {
    Desk d;
    Pace pace;
    pace.min_delay = pace.max_delay = 5;
    pace.host_requests = 2;
    const double start = d.clock;
    auto one = std::make_unique<Pacer::Slot>(d.pacer, "a.test", pace);
    auto two = std::make_unique<Pacer::Slot>(d.pacer, "a.test", pace);  // while the first is still open
    CHECK_EQ(d.clock - start, 5.0);
    std::atomic<bool> third{false};
    std::thread waiting([&] { Pacer::Slot slot(d.pacer, "a.test", pace); third = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!third);
    one.reset();
    waiting.join();
    CHECK(third);
}

// ── Tor ──

namespace {

// A stand-in for Tor: answers name look-ups with `address`, then serves a page on any stream it opens.
struct FakeTor {
    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    int port = 0;
    std::vector<std::string> users, looked_up, connected;
    std::thread thread;
    explicit FakeTor(const std::string& address) {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listener, reinterpret_cast<sockaddr*>(&at), sizeof at);
        ::listen(listener, 8);
        socklen_t size = sizeof at;
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&at), &size);
        port = ntohs(at.sin_port);
        thread = std::thread([this, address] {
            for (;;) {
                const int c = ::accept(listener, nullptr, nullptr);
                if (c < 0) return;
                serve(c, address);
                ::close(c);
            }
        });
    }
    ~FakeTor() {
        ::shutdown(listener, SHUT_RDWR);
        thread.join();
        ::close(listener);
    }
    std::string proxy() const { return "socks5h://127.0.0.1:" + std::to_string(port); }

private:
    static std::string take(int c, size_t n) {
        std::string out(n, '\0');
        return n && ::recv(c, out.data(), n, MSG_WAITALL) != static_cast<ssize_t>(n) ? std::string(n, '\0') : out;
    }
    static size_t length(int c) { return static_cast<unsigned char>(take(c, 1)[0]); }
    void serve(int c, const std::string& address) {
        take(c, 1);
        take(c, length(c));
        ::send(c, "\x05\x02", 2, MSG_NOSIGNAL);
        take(c, 1);
        users.push_back(take(c, length(c)));
        take(c, length(c));
        ::send(c, "\x01\x00", 2, MSG_NOSIGNAL);
        const auto ask = take(c, 4);
        char text[INET6_ADDRSTRLEN];
        const auto target = ask[3] == 3 ? take(c, length(c)) : std::string(inet_ntop(AF_INET, take(c, 4).data(), text, sizeof text));
        take(c, 2);
        in_addr bytes{};
        inet_pton(AF_INET, address.c_str(), &bytes);
        const auto reply = std::string("\x05\x00\x00\x01", 4) + std::string(reinterpret_cast<const char*>(&bytes), 4) + std::string(2, '\0');
        ::send(c, reply.data(), reply.size(), MSG_NOSIGNAL);
        if (static_cast<unsigned char>(ask[1]) == 0xF0) { looked_up.push_back(target); return; }
        connected.push_back(target);
        std::string request;
        char one;
        while (request.find("\r\n\r\n") == std::string::npos && ::recv(c, &one, 1, 0) == 1) request += one;
        const auto page = answer("Content-Type: text/html\r\n", "through tor");
        ::send(c, page.data(), page.size(), MSG_NOSIGNAL);
    }
};

const std::string kOnionItem = "seeds = [{ url = \"http://" + kOnion + "/a\", kind = \"item\" }]\nroute = \"tor\"\n";
const std::string kOnionHosts = "\"" + kOnion + "\", \"site.test\"";

}  // namespace

TEST(an_onion_address_carries_its_own_check) {
    CHECK(is_onion_v3(kOnion) && is_onion_v3("www." + kOnion) && is_onion_v3("2GZYXA5ihm7nsggfxnu52rck2vv4rvmdlkiu3zzui5du4xyclen53wid.onion"));
    CHECK(!is_onion_v3("abcdefghijklmnop.onion") && !is_onion_v3("3gzyxa5ihm7nsggfxnu52rck2vv4rvmdlkiu3zzui5du4xyclen53wid.onion"));
    CHECK(!is_onion_v3("site.test") && !is_onion_v3("onion") && !is_onion_v3(std::string(56, '1') + ".onion"));
    CHECK(refused_because("route = \"tor\"\nseeds = [{ url = \"http://abcdefghijklmnop.onion/a\", kind = \"item\" }]\n", "\"abcdefghijklmnop.onion\"")
              .find("not a valid onion address") != std::string::npos);
}

TEST(a_name_is_looked_up_through_tor_and_a_private_answer_is_refused) {
    FetchRequest request;
    request.url = "http://site.test/a";
    request.timeout = 5;
    request.isolation = "ghimera-one";
    request.tor_check = true;
    CurlTransport curl;
    {
        FakeTor tor("93.184.216.34");
        request.proxy = tor.proxy();
        CHECK_EQ(curl.get(request).body, std::string("through tor"));
        CHECK_EQ(join(tor.looked_up, ","), std::string("site.test"));
        CHECK_EQ(join(tor.connected, ","), std::string("93.184.216.34"));  // the checked address, never a second look-up
        CHECK_EQ(join(tor.users, ","), std::string("ghimera-one,ghimera-one"));
        request.url = "http://" + kOnion + "/a";  // an onion name has no address to look up
        CHECK_EQ(curl.get(request).body, std::string("through tor"));
        CHECK_EQ(tor.connected.back(), kOnion);
        CHECK_EQ(tor.looked_up.size(), size_t(1));
    }
    request.url = "http://site.test/a";
    std::string said;
    try { curl.get(request); } catch (const FetchError& e) { said = e.what(); }
    CHECK(starts_with(said, "tor: "));
    FakeTor inside("192.168.1.1");
    request.proxy = inside.proxy();
    try { curl.get(request); } catch (const FetchError& e) { said = e.what(); }
    CHECK(starts_with(said, "guard: ") && said.find("192.168.1.1") != std::string::npos);
    CHECK(inside.connected.empty());
}

TEST(tor_that_does_not_answer_is_named) {
    Desk d;
    CurlTransport curl;
    d.options.tor_proxy = "socks5h://127.0.0.1:1";
    Runner runner(curl, d.state, d.pacer, d.decisions, d.options);
    const auto r = runner.run(watch(kItem + "route = \"tor\"\n", "\"site.test\"", "[pace]\nmax_retries = 0\n"), utc_stamp(d.clock));
    CHECK(!why(r, "tor_unavailable").empty());
    CHECK(why(r, "fetch_failed").empty());
}

TEST(tor_rules_say_what_is_read_and_where_a_redirect_may_lead) {
    CHECK(refused_because(kOnionItem + "tor = { onion = false }\n", kOnionHosts).find("onion is false") != std::string::npos);
    CHECK(refused_because(kItem + "route = \"tor\"\ntor = { open_web = false }\n").find("open_web is false") != std::string::npos);
    CHECK(refused_because(kItem + "tor = { fresh_circuit = true }\n").find("requires route") != std::string::npos);
    CHECK(refused_because(kItem + "route = \"tor\"\ntor = { bridges = true }\n").find("not a field") != std::string::npos);
    const auto run = [](const std::string& tor) {
        Desk d;
        d.options.tor_proxy = "socks5h://127.0.0.1:9050";
        d.web.move("http://" + kOnion + "/a", "https://site.test/a");
        d.web.page("https://site.test/a", article("Open", "On the open web."));
        const auto r = d.run(watch(kOnionItem + tor, kOnionHosts));
        CHECK_EQ(d.web.asked("https://site.test"), r.items.size() == 1);
        return r.items.size();
    };
    CHECK_EQ(run(""), size_t(1));
    CHECK_EQ(run("tor = { cross_network_redirects = false }\n"), size_t(0));
    CHECK_EQ(run("tor = { open_web = false }\n"), size_t(0));
}

TEST(a_fresh_circuit_is_a_new_name_for_every_request) {
    const auto names = [](const std::string& tor) {
        Desk d;
        d.options.tor_proxy = "socks5h://127.0.0.1:9050";
        d.web.page("https://site.test/", "<a href='/news/1'>One</a>");
        d.web.move("https://site.test/news/1", "/news/one");
        d.web.page("https://site.test/news/one", article("One", "a"));
        CHECK_EQ(d.run(watch(kList + "route = \"tor\"\n" + tor)).items.size(), size_t(1));
        std::set<std::string> out;
        for (const auto& request : d.web.requests) {
            CHECK(request.tor_check == (tor.find("check_address") == std::string::npos));
            out.insert(request.isolation);
        }
        return out.size();
    };
    CHECK_EQ(names(""), size_t(1));
    CHECK_EQ(names("tor = { fresh_circuit = true, check_address = false }\n"), size_t(4));  // robots, list, redirect, page
}

TEST(a_whole_file_can_go_through_tor_records_included) {
    const std::string records = "seeds = [{ url = \"https://site.test/r.json\", kind = \"records\", records = { id = \"{i}\", title = \"{t}\", url = \"{u}\", published = \"p\" } }]\n";
    const auto spec = watch(records, "\"site.test\"", "route = \"tor\"\ntor = { connect_timeout_seconds = 60 }\n");
    CHECK(spec.sites.front().via_tor);
    CHECK_EQ(spec.sites.front().tor.connect_timeout, 60.0);
    CHECK(!watch(kItem + "route = \"direct\"\n", "\"site.test\"", "route = \"tor\"\ntor = { fresh_circuit = true }\n").sites.front().via_tor);
    Desk d;
    d.options.tor_proxy = "socks5h://127.0.0.1:9050";
    d.web.page("https://site.test/r.json", R"([{"i":"1","t":"One","u":"https://site.test/one","p":"2026-12-08"}])", "application/json");
    const auto r = d.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    for (const auto& request : d.web.requests) CHECK_EQ(request.proxy, std::string("socks5h://127.0.0.1:9050"));
}

// ── asking again only when a page changed ──

namespace {

std::string asked_with(const Web& web, const std::string& url) {
    const auto* request = web.last(url);
    if (request) for (const auto& [name, value] : request->headers) if (name == "If-None-Match") return value;
    return "";
}

// Reads one item twice and says which validator the second request carried.
std::string second_visit(const std::string& first, const std::string& second, double later = 1800, const std::string& cache = "",
                         const std::function<void()>& between = {}) {
    Desk d;
    d.options.tor_proxy = "socks5h://127.0.0.1:9050";
    auto& page = d.web.page("https://site.test/a", article("One", "Text."));
    page.headers["etag"] = "\"v1\"";
    if (!cache.empty()) page.headers["cache-control"] = cache;
    CHECK_EQ(d.run(watch(kItem + first)).items.size(), size_t(1));
    d.clock += 1000;
    d.run(watch(kItem + first));  // binds the validator to the kept version
    if (between) between();
    d.clock += later;
    d.run(watch(kItem + second));
    return asked_with(d.web, "https://site.test/a");
}

}  // namespace

TEST(validators_end_with_their_age_their_session_and_no_store) {
    ::setenv("FETCHING_COOKIE", "sid=one", 1);
    const std::string kept = "\"v1\"";
    CHECK_EQ(second_visit("", ""), kept);
    CHECK_EQ(second_visit("", "", 1800, "max-age=60"), kept);
    CHECK_EQ(second_visit("", "", 1800, "private, No-Store"), std::string());
    const std::string hour = "validator_max_age_seconds = 3600\n";
    CHECK_EQ(second_visit(hour, hour, 1800), kept);
    CHECK_EQ(second_visit(hour, hour, 7200), std::string());
    CHECK_EQ(second_visit("", session(kCookie)), std::string());
    CHECK_EQ(second_visit(session(kCookie), session(kCookie)), kept);
    CHECK_EQ(second_visit(session(kCookie), session(kCookie), 1800, "", [] { ::setenv("FETCHING_COOKIE", "sid=two", 1); }), std::string());
    CHECK_EQ(second_visit(session(kCookie), ""), std::string());
    CHECK_EQ(second_visit("route = \"tor\"\n", "route = \"tor\"\n"), kept);
    CHECK_EQ(second_visit("", "route = \"tor\"\n"), std::string());
    CHECK_EQ(second_visit("", "user_agent = \"Other/1\"\n"), std::string());
    CHECK(refused_because(kItem + "validator_max_age_seconds = 5\n").find("validator_max_age_seconds") != std::string::npos);
}

// ── how far links are followed ──

TEST(linked_documents_can_be_followed_further) {
    const auto read = [](const std::string& setting) {
        Desk d;
        d.web.page("https://site.test/", "<a href='/news/1'>One</a>");
        d.web.page("https://site.test/news/1", "<h1>One</h1><article><p>See <a href='/docs/1'>it</a>.</p></article>");
        for (int i = 1; i <= 5; ++i)
            d.web.page("https://site.test/docs/" + std::to_string(i), "<h1>D" + std::to_string(i) + "</h1><article><p>Cites <a href='/docs/" +
                       std::to_string(i + 1) + "'>more</a> and <a href='/docs/1'>the first</a>.</p></article>");
        const auto spec = watch(kList + "read_linked = ['/docs/']\n" + setting);
        for (int run = 0; run < 7; ++run) { d.run(spec); d.clock += 1800; }
        int documents = 0;
        for (int i = 1; i <= 5; ++i) documents += d.web.count("https://site.test/docs/" + std::to_string(i));
        return documents;
    };
    CHECK_EQ(read(""), 1);
    CHECK_EQ(read("linked_depth = 3\n"), 3);
    CHECK(refused_because(kList + "linked_depth = 2\n").find("requires read_linked") != std::string::npos);
}

TEST(a_page_can_give_a_few_links_at_a_time_and_none_is_lost) {
    Desk d;
    std::string list;
    for (int i = 1; i <= 5; ++i) {
        list += "<a href='/news/" + std::to_string(i) + "'>n</a>";
        d.web.page("https://site.test/news/" + std::to_string(i), article("N" + std::to_string(i), "Text."));
    }
    d.web.page("https://site.test/", list).headers["etag"] = "\"same\"";
    const auto spec = watch(kList + "max_links_per_page = 2\n");
    const auto first = d.run(spec);
    CHECK_EQ(first.items.size(), size_t(2));
    CHECK_EQ(first.items.front().str("title"), std::string("N1"));
    CHECK_EQ(first.receipt.find("sites")->find("s")->integer("links_left_for_later"), 3);
    d.clock += 1800;
    CHECK_EQ(d.run(spec).items.size(), size_t(2));
    CHECK_EQ(asked_with(d.web, "https://site.test/"), std::string());
    d.clock += 1800;
    CHECK_EQ(d.run(spec).items.size(), size_t(1));
    d.clock += 1800;
    CHECK_EQ(d.run(spec).items.size(), size_t(0));
    CHECK_EQ(asked_with(d.web, "https://site.test/"), std::string("\"same\""));
}

// ── JSON APIs ──

namespace {

const std::string kApi = R"toml(seeds = [{ url = "https://site.test/api/works/A", kind = "json", title = "Works", keep_document = true, links = [
    { relation = "references", rows = "cites", address = "https://site.test/paper/{value}" , url = "id", title = "name", id = "id", date = "day" },
    { relation = "cited_by", rows = ["cited.by"], url = "" },
    { relation = "pagination", rows = "meta", url = "next" } ] }]
)toml";

std::string api(const std::string& needle, const std::string& replacement) { return replace_all(kApi, needle, replacement); }
const std::string kApiSite = api(", url = \"\" }", " }");

const std::string kAnswer = R"({"cites":[{"id":"B/1","name":"Paper B","day":"2026-12-01"},{"id":7,"name":"Paper C"}],
    "cited.by":["https://site.test/paper/D","https://elsewhere.test/paper/E"],"meta":{"next":"https://site.test/api/works/A?page=2"}})";

}  // namespace

TEST(an_api_names_pages_by_id_says_who_cites_whom_and_where_it_goes_on) {
    Desk d;
    d.web.page("https://site.test/api/works/A", kAnswer, "application/json");
    d.web.page("https://site.test/api/works/A?page=2", R"({"cites":[{"id":"F","name":"Paper F"}],"meta":{"next":null}})", "application/json");
    for (const char* id : {"B%2F1", "7", "D", "F"}) d.web.page(std::string("https://site.test/paper/") + id, article(id, "The paper."));
    const auto r = d.run(watch(kApiSite));
    CHECK(!d.web.asked("https://elsewhere.test"));
    CHECK_EQ(r.receipt.find("sites")->find("s")->integer("api_references"), 3);
    CHECK_EQ(r.receipt.find("sites")->find("s")->integer("api_cited_by"), 2);
    std::map<std::string, const json::Value*> by_url;
    int documents = 0;
    for (const auto& item : r.items) {
        documents += item.find("watch")->str("item_kind") == "api_page";
        by_url[item.str("url")] = &item;
    }
    CHECK_EQ(r.items.size(), size_t(6));  // four papers, two answers of the API
    CHECK_EQ(documents, 2);
    const auto* cited = by_url["https://site.test/paper/D"];
    CHECK(cited != nullptr);
    const auto& relation = cited->find("provider_record")->find("api_relations")->as_array().front();
    CHECK_EQ(relation.str("relation"), std::string("cited_by"));
    CHECK_EQ(relation.str("page"), std::string("https://site.test/api/works/A"));
    CHECK_EQ(relation.str("locator"), std::string("/cited.by/0"));
    const auto* paper = by_url["https://site.test/paper/B%2F1"];
    CHECK(paper && paper->find("provider_record")->find("api_relations")->as_array().front().str("locator") == "/cites/0/id");
    CHECK_EQ(paper ? paper->str("published_at").substr(0, 10) : "", std::string("2026-12-01"));
    const auto* page = by_url["https://site.test/api/works/A"];
    CHECK(page && page->str("title") == "Works" && page->str("text").find("Paper B") != std::string::npos);
    CHECK_EQ(page->find("provider_record")->find("listing")->find("entries")->as_array().size(), size_t(5));
}

TEST(an_apis_own_answers_are_followed_to_a_depth) {
    const auto papers = [](const std::string& depth) {
        Desk d;
        for (const char* id : {"A", "B", "C"}) {
            const std::string next(1, static_cast<char>(id[0] + 1));
            d.web.page(std::string("https://site.test/api/works/") + id, "{\"refs\":[\"" + next + "\"],\"pages\":[\"https://site.test/paper/" + next + "\"]}", "application/json");
            d.web.page("https://site.test/paper/" + next, article(next, "The paper."));
        }
        const auto r = d.run(watch("max_pages_per_run = 10\nexplore = ['/api/works/']\n" + depth +
            "seeds = [{ url = \"https://site.test/api/works/A\", kind = \"json\", links = [{ relation = \"references\", rows = \"refs\", address = \"https://site.test/api/works/{value}\" }, { rows = \"pages\" }] }]\n"));
        return r.items.size();
    };
    CHECK_EQ(papers(""), size_t(2));
    CHECK_EQ(papers("explore_depth = 2\n"), size_t(3));
}

TEST(an_api_answer_that_is_ambiguous_or_misdescribed_is_refused) {
    const auto links = watch(kApiSite).sites.front().seeds.front().links;
    CHECK_EQ(links.size(), size_t(3));
    const auto list = read_api_listing(kAnswer, "https://site.test/api/works/A", links);
    CHECK_EQ(list.entries.size(), size_t(5));
    CHECK_EQ(list.entries[1].url, std::string("https://site.test/paper/7"));
    CHECK_EQ(list.entries[4].relation + " " + list.entries[4].locator, std::string("pagination /meta/next"));
    const std::string url = "https://site.test/api";
    CHECK_THROWS(read_api_listing(R"({"cites":[],"cites":[]})", url, links));
    CHECK_THROWS(read_api_listing(R"({"cites":[{"id":{"nested":1}}]})", url, links));
    CHECK_THROWS(read_api_listing(R"({"other":[]})", url, links));
    CHECK_THROWS(read_api_listing("not json", url, links));
    std::string many = R"({"cites":[)";
    for (int i = 0; i < 10001; ++i) many += std::string(i ? "," : "") + "{\"id\":\"x\"}";
    CHECK_THROWS(read_api_listing(many + "]}", url, links));
    CHECK(refused_because(api("{value}\"", "{value}/{value}\"")).find("{value} once") != std::string::npos);
    CHECK(refused_because(api("https://site.test/paper/{value}", "https://{value}.test/paper")).find("after the host") != std::string::npos);
    CHECK(refused_because(api("title = \"Works\", ", "")).find("names the document") != std::string::npos);
    CHECK(refused_because("seeds = [{ url = \"https://site.test/a\", kind = \"json\" }]\n").find("links") != std::string::npos);
    CHECK(refused_because("seeds = [{ url = \"https://site.test/a\", kind = \"list\", attachments = true }]\nfollow = ['x']\n").find("feed seeds") != std::string::npos);
}

// ── feeds kept as documents ──

namespace {

const std::string kRss = R"(<rss version="2.0"><channel><title>Ports feed</title><language>zh-CN</language>
<item><title>Port infrastructure report</title><link>/news/1</link><description>Native &lt;b&gt;port&lt;/b&gt; construction</description>
<guid isPermaLink="false">item-1</guid><pubDate>2026-12-08</pubDate><enclosure url="/files/report.pdf" type="application/pdf" length="1"/></item>
<item><title>B</title><guid isPermaLink="false">https://site.test/b</guid></item><item><title>C</title><link>javascript:alert(1)</link></item></channel></rss>)";
const std::string kAtom = R"(<feed xmlns="http://www.w3.org/2005/Atom" xml:base="/data/" xml:lang="zh-Hans"><title type="text">港口 &lt;原文&gt;</title>
<entry xml:base="reports/"><id>native-id</id><title>港口报告</title><summary type="html">&lt;b&gt;原始公告&lt;/b&gt;</summary><link href="port"/>
<link rel="self" href="manifest"/><link rel="enclosure" href="attachment.pdf"/></entry></feed>)";
const std::string kJsonFeed = R"({"version":"https://jsonfeed.org/version/1.1","title":"港口消息","language":"zh-Hans","items":[{"id":"post-1","url":"/plain",
"title":"港口报告","content_text":"原始港口公告","date_published":"2026-12-08","attachments":[{"url":"/report.pdf","mime_type":"application/pdf"}]}]})";

}  // namespace

TEST(feeds_are_read_with_their_words_and_attached_files) {
    const std::string base = "https://source.example/root/feed";
    const auto rss = read_feed(kRss, base, true);
    CHECK_EQ(rss.format + " " + rss.title + " " + rss.language, std::string("rss Ports feed zh-CN"));
    CHECK_EQ(join(rss.links(), " "), std::string("https://source.example/news/1 https://source.example/files/report.pdf"));
    CHECK_EQ(rss.entries.size(), size_t(4));
    CHECK_EQ(rss.entries[0].content, std::string("Native port construction"));
    CHECK_EQ(rss.entries[0].id + " " + rss.entries[0].date, std::string("item-1 2026-12-08"));
    CHECK_EQ(read_feed(kRss, base, false).links().size(), size_t(1));
    const auto atom = read_feed(kAtom, base, true);
    CHECK_EQ(atom.title + " " + atom.language, std::string("港口 <原文> zh-Hans"));
    CHECK_EQ(join(atom.links(), " "), std::string("https://source.example/data/reports/port https://source.example/data/reports/attachment.pdf"));
    CHECK_EQ(atom.entries[0].content, std::string("原始公告"));
    const auto feed = read_feed(kJsonFeed, base, true);
    CHECK_EQ(join(feed.links(), " "), std::string("https://source.example/plain https://source.example/report.pdf"));
    CHECK(feed.text().find("原始港口公告") != std::string::npos);
    for (const char* bad : {"<!DOCTYPE rss [<!ENTITY x \"p\">]><rss version=\"2.0\"><channel><title>&x;</title></channel></rss>",
                            "<rss version=\"2.0\"><channel><title>bad", "<html><body>Not a feed</body></html>", "{\"items\":[]}"})
        CHECK_THROWS(read_feed(bad, base, true));
}

TEST(a_feed_can_be_kept_and_its_files_followed) {
    Desk d;
    d.web.page("https://site.test/feed", kRss, "application/rss+xml");
    d.web.page("https://site.test/files/report.pdf", "%PDF-1.4 x", "application/pdf");
    const std::string seed = "seeds = [{ url = \"https://site.test/feed\", kind = \"feed\", keep_document = true, attachments = true }]\nfollow = ['/news/', '\\.pdf$']\nrevisit_after_seconds = [600]\n";
    const auto r = d.run(watch(seed));  // the article itself is gone: its summary is what remains
    CHECK_EQ(r.items.size(), size_t(2));
    const auto& kept = r.items.front();
    CHECK_EQ(kept.str("title"), std::string("Ports feed"));
    CHECK_EQ(kept.str("language"), std::string("zh-CN"));
    CHECK(kept.str("text").find("Native port construction") != std::string::npos);
    CHECK_EQ(kept.find("watch")->str("item_kind") + " " + kept.find("watch")->str("extraction"), std::string("feed rss"));
    CHECK_EQ(kept.find("watch")->str("body_sha256"), sha256_hex(kRss));
    CHECK_EQ(r.items.back().str("url"), std::string("https://site.test/files/report.pdf"));
    d.clock += 1800;
    const auto again = d.run(watch(seed));  // unchanged, and never revisited as if it were an article
    for (const auto& item : again.items) CHECK(item.str("url") != "https://site.test/feed");
    CHECK_EQ(d.web.count("https://site.test/feed"), 2);
    d.web.page("https://site.test/feed", replace_all(kRss, "Ports feed", "Ports, renamed"), "application/rss+xml");
    d.clock += 1800;
    const auto changed = d.run(watch(seed));
    CHECK_EQ(changed.items.size(), size_t(1));
    CHECK_EQ(changed.items.front().str("title"), std::string("Ports, renamed"));
    CHECK_EQ(changed.items.front().integer("version"), 2);
    Desk plain;
    plain.web.pages = d.web.pages;
    plain.run(watch("seeds = [{ url = \"https://site.test/feed\", kind = \"feed\" }]\nfollow = ['/news/', '\\.pdf$']\n"));
    CHECK_EQ(plain.web.count("https://site.test/files/report.pdf"), 0);
}

// ── nothing here changes a file that does not ask for it ──

TEST(files_without_the_fetching_settings_keep_their_digest) {
    const auto spec = watch(kList);
    const auto& site = spec.canonical_value.find("sites")->as_array().front();
    for (const char* key : {"user_agent", "ports", "content_types", "validator_max_age_seconds", "max_links_per_page", "linked_depth", "tor", "route"})
        CHECK(!site.has(key));
    for (const char* key : {"name", "cache_seconds", "when_refused"}) CHECK(!site.find("robots")->has(key));
    for (const char* key : {"links", "title", "keep_document", "attachments"}) CHECK(!site.find("seeds")->as_array().front().has(key));
    for (const char* key : {"max_header_bytes", "route", "tor", "user_agent"}) CHECK(!spec.canonical_value.has(key));
    for (const char* key : {"backoff_multiplier", "retry_backoff_seconds", "retry_jitter_seconds", "host_requests"}) CHECK(!spec.canonical_value.find("pace")->has(key));
    const auto old = [](const std::string& top, const std::string& site) {
        return "schema = \"ghimera.watch/1\"\nwatch_id = \"f\"\ntitle = \"F\"\nrecord_source = \"outlet_fetch\"\nschedule = \"0 * * * *\"\n" + top +
               "[[sites]]\nsite_id = \"s\"\nhosts = [\"site.test\"]\n" + site;
    };
    CHECK_EQ(load_spec_toml(old("", kList)).schema, std::string("ghimera.watch/1"));
    for (const char* line : {"user_agent = \"A/1\"\n", "route = \"tor\"\n", "max_header_bytes = 4096\n", "[pace]\nhost_requests = 2\n", "[pace]\nretry_backoff_seconds = 2\n"})
        CHECK_THROWS(load_spec_toml(old(line, kList)));
    for (const char* line : {"ports = [443]\n", "content_types = [\"text/html\"]\n", "linked_depth = 1\n", "robots = { when_refused = \"open\" }\n", "tor = {}\n"})
        CHECK_THROWS(load_spec_toml(old("", kList + line)));
}

// ── pictures before they are stored ──

TEST(pictures_are_decoded_and_read_before_they_are_stored) {
    if (skipped(kBwrap, "bubblewrap") || skipped(kPdfium, "PDFium") || skipped(kTesseract, "Tesseract")) return;
    const std::string media = "[sites.media]\ncapture = true\n[sites.media.pictures]\n", reading = media + "[sites.media.pictures.reading]\nfallback_languages = [\"eng\"]\n";
    // Left out, it changes nothing: neither the recipe's canonical form nor its digest.
    const auto plain = watch(kItem + media);
    CHECK(!plain.canonical_value.find("sites")->as_array().front().find("media")->find("pictures")->has("reading"));
    CHECK(plain.digest != watch(kItem + reading).digest);
    CHECK(refused_because(kItem + media + "[sites.media.pictures.reading]\nwords = true\n").find("fallback_languages") != std::string::npos);
    CHECK(refused_because(kItem + reading + "language = \"eng\"\n").find("media.pictures.reading.language: is not a field here") != std::string::npos);
    CHECK(refused_because(kItem + reading + "language_routes = { ja = [] }\n").find("language_routes.ja") != std::string::npos);

    docs::Documents documents(settings("tesseract_library = \"" + kTesseract + "\"\ntessdata_directory = \"" + kTessdata + "\"\ntesseract_languages = [\"eng\"]\n"));
    const docs::Pdfium library(kPdfium);
    const auto sign = docs::png(docs::Pdf(library, pdf({at(60, 700, "PORT CLOSED", 40)})).draw(0, 1, 10000000));
    auto bomb = sign;
    bomb[17] = '\x20';  // says it is two million pixels wide
    Desk d;
    d.web.page("https://site.test/a", "<h1>One</h1><article><p>Text.</p><img src='/sign.png'><img src='/bomb.png'></article>");
    d.web.page("https://site.test/sign.png", sign, "image/png");
    d.web.page("https://site.test/bomb.png", bomb, "image/png");
    const auto spec = watch(kItem + reading);
    const auto first = d.run(spec);
    const auto& pending = first.receipt.find("media_pending")->as_array().front();
    write_file_atomic(d.dir + "/admissions", "{\"schema\":\"ghimera.media-admissions/1\",\"expires_at\":\"2099-01-01T00:00:00Z\",\"entries\":[{\"source\":\"outlet_fetch\",\"item_id\":\"" +
                      pending.str("item_id") + "\",\"content_sha256\":\"" + pending.str("content_sha256") + "\",\"decision\":\"allow\"}]}");
    ::chmod((d.dir + "/admissions").c_str(), 0600);
    const MediaAdmissions admissions(d.dir + "/admissions");
    DirectoryStore store(d.dir + "/media");
    d.options.media_admissions = &admissions;
    d.options.media_store = &store;
    d.options.media_spool_directory = d.dir;
    d.clock += 1800;
    // Without a reader nothing unread is stored, and the run says why.
    const auto without = d.run(spec);
    CHECK(why(without, "picture_not_checked").find("tesseract_library") != std::string::npos);
    d.options.documents = &documents;
    d.clock += 1800;
    const auto with = d.run(spec);
    CHECK_EQ(with.items.size(), size_t(1));
    const auto& refs = with.items.front().find("media_refs")->as_array();
    CHECK_EQ(refs.at(0).str("outcome") + " " + refs.at(1).str("outcome"), std::string("stored not_media"));
    CHECK(why(with, "unsafe_picture").find("max_pixels") != std::string::npos);
    const auto& read = with.items.front().find("provider_record")->find("pictures_read")->as_array();
    CHECK_EQ(read.size(), size_t(1));
    const auto& ocr = *read[0].find("ocr");
    CHECK_EQ(ocr.str("image_sha256"), refs[0].str("sha256"));
    CHECK_EQ(ocr.find("spans")->as_array().at(1).str("text"), std::string("CLOSED"));
    CHECK(read[0].integer("ordinal", -1) == 0 && read[0].integer("omitted_words", -1) == 0);
}
