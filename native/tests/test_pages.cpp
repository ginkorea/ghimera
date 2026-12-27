// Pages parsed in a locked-down child: the same answers as in this process, a page that breaks the
// parser costs only itself, and nothing is in reach from inside.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <map>

#include "pace.hpp"
#include "pages.hpp"
#include "policy.hpp"
#include "runner.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

std::string temp_dir();

namespace {

const std::string kHere = GHN_FIXTURES;

struct Pages : Transport {
    std::map<std::string, Response> held;
    Response get(const FetchRequest& req) override {
        Response r;
        if (auto it = held.find(req.url); it != held.end()) r = it->second;
        else { r.status = 404; r.headers["content-type"] = "text/html"; }
        r.url = r.final_url = req.url;
        return r;
    }
    std::string impersonation(const std::string&) const override { return "none"; }
    void page(const std::string& path, const std::string& body, const std::string& type = "text/html; charset=utf-8") {
        Response r;
        r.status = 200;
        r.headers["content-type"] = type;
        r.body = body;
        held["https://site.test" + path] = r;
    }
};

struct Desk {
    std::string dir = temp_dir();
    double clock = 1796808000.0;
    State state{dir + "/state", true};
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { clock += s; }, 11, 1e9};
    Decisions decisions;
    Pages net;
    RunnerOptions options;
    explicit Desk(std::shared_ptr<const PageReader> pages = nullptr) {
        decisions.load_toml("schema = \"ghimera.decisions/1\"\n[[decision]]\nid = \"test.pages\"\nsources = [\"*\"]\nhosts = [\"site.test\"]\n"
                            "decision = \"collect\"\nrobots = \"obey\"\n");
        options.egress = "node";
        options.robots = std::make_shared<RobotsCache>();
        options.pages = std::move(pages);
        net.page("/", "<table><tr><td>(12)</td><td><a href='/news/1'>One</a></td></tr></table><a href='/news/2'>Two</a> <a href='/news/3'>Three</a>");
        for (const char* one : {"1", "2", "3"})
            net.page("/news/" + std::string(one), "<html lang='ja'><title>記事 " + std::string(one) + "</title><time datetime='2026-12-0" + one + "T10:00:00+09:00'></time><p class='by'>記者</p>"
                     "<article>本文です。<a href='/more?a=1&amp;b=2'>続き</a><img src='/a.png' alt='写真'></article></html>");
        net.page("/feed", "<?xml version='1.0'?><rss><channel><title>F</title><item><link>https://site.test/news/1</link><title>One</title><description>&lt;b&gt;Lead&lt;/b&gt;</description>"
                 "<pubDate>Tue, 01 Dec 2026 10:00:00 GMT</pubDate></item></channel></rss>", "application/rss+xml");
        net.page("/thread/9", "<h1>T</h1><div class='p' id='p1'><b>ann</b><i>2026-12-01 10:00</i><s>first</s></div><div class='p' id='p2'><b>bob</b><i>2026-12-01 11:00</i><s>second</s></div>");
        net.page("/locked", "<html><title>Just a moment...</title><div class='cf-turnstile'></div></html>");
    }
    std::string run(const std::string& site, const std::string& source = "outlet_fetch") {
        const auto spec = load_spec_toml("schema = \"ghimera.watch/2\"\nwatch_id = \"pages\"\ntitle = \"P\"\nrecord_source = \"" + source +
                                         "\"\nschedule = \"0 * * * *\"\n[[sites]]\nsite_id = \"s\"\nhosts = [\"site.test\"]\n" + site);
        Runner runner(net, state, pacer, decisions, options);
        last = runner.run(spec, utc_stamp(clock));
        std::string all;
        for (const auto& item : last.items) all += json::dump(item) + "\n";
        return all + json::dump(*last.receipt.find("refusals"));
    }
    RunResult last;
};

SealedPages rules(const std::string& in_place_of_bubblewrap) {
    SealedPages rules;
    rules.bubblewrap = kHere + "/" + in_place_of_bubblewrap;
    return rules;
}

const std::string kList = "seeds = [{ url = \"https://site.test/\", kind = \"list\" }]\nfollow = ['/news/']\n";

}  // namespace

TEST(a_locked_down_reader_answers_as_this_process_does) {
    const auto pages = std::make_shared<PageReader>(rules("no_bubblewrap.sh"));
    CHECK(pages->sealed());
    for (const std::string& site : {
             kList + "cookies = { sid = \"secret\" }\ncookie_reason = \"r\"\n[sites.extraction]\nauthor = [\".by\"]\nbody = [\".gone\", \"article\"]\nrelocate_min_percent = 60\nlink_words = true\nrecord_reading = true\n"
                     "[sites.media]\ncapture = true\nkinds = [\"image\"]\nhosts = [\"site.test\"]\n",
             std::string("seeds = [{ url = \"https://site.test/feed\", kind = \"feed\", keep_document = true }]\nfollow = ['/news/']\n"),
             std::string("seeds = [{ url = \"https://site.test/locked\", kind = \"item\" }]\n")}) {
        Desk here, there(pages);
        const auto expected = here.run(site);
        CHECK(expected.size() > 100);
        CHECK_EQ(there.run(site), expected);
    }
    const std::string forum = "seeds = [{ url = \"https://site.test/thread/9\", kind = \"item\" }]\n[sites.thread]\npost = \".p\"\nid = { attribute = \"id\" }\nauthor = \"b\"\ntime = \"i\"\nbody = \"s\"\n";
    Desk here, there(pages);
    const auto expected = here.run(forum, "forum_web");
    CHECK_EQ(here.last.items.size(), size_t(3));
    CHECK_EQ(there.run(forum, "forum_web"), expected);
}

TEST(a_page_that_breaks_the_reader_costs_only_itself) {
    auto broken = rules("broken_page_reader.py");
    broken.processes = 1;
    broken.timeout_seconds = 3;
    Desk d(std::make_shared<PageReader>(broken));
    const auto all = d.run(kList);
    CHECK_EQ(d.last.items.size(), size_t(1));
    CHECK_EQ(d.last.items.front().str("title"), std::string("記事 3"));
    size_t lost = 0;
    for (const auto& refusal : d.last.receipt.find("refusals")->as_array())
        lost += refusal.str("detail").find("the locked-down page reader gave no answer") != std::string::npos;
    CHECK_EQ(lost, size_t(2));
}

TEST(a_reader_process_ends_after_its_share_of_pages) {
    auto few = rules("no_bubblewrap.sh");
    few.processes = 1;
    few.limits.answers = 1;
    const PageReader pages(few);
    for (int i = 0; i < 3; ++i) CHECK_EQ(pages.barrier("text/html", "<div class='g-recaptcha'></div>"), std::string("challenge_not_solved"));
}

TEST(what_a_sealed_reader_cannot_read_is_said) {
    auto none = rules("absent");
    CHECK_THROWS(PageReader{none});
    const PageReader pages(rules("no_bubblewrap.sh"));
    try { pages.sitemap("<urlset", "https://site.test/map.xml", 1000, 10); CHECK(false); }
    catch (const std::exception& e) { CHECK(std::string(e.what()).find("worker") == std::string::npos); }  // the parser's own words
    CHECK_THROWS(read_sealed_pages(toml_to_json("schema = \"ghimera.sealed-pages/1\"\nmemory_mib = 1\n")));
    CHECK_THROWS(read_sealed_pages(toml_to_json("schema = \"ghimera.sealed-pages/1\"\nbubblewrap = \"bwrap\"\n")));
    CHECK_EQ(read_sealed_pages(toml_to_json(read_file(kHere + "/../../../examples/native-sealed-pages.toml"))).processes, 2);
}

TEST(nothing_is_in_reach_from_inside_the_sandbox) {
    const auto works = [] { return std::system("/usr/bin/bwrap --unshare-all --ro-bind / / true >/dev/null 2>&1") == 0; };
    if (!works()) { std::cerr << "  note: no bubblewrap here, so the sandbox itself is not tested\n"; return; }
    const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof address;
    CHECK(::bind(listener, reinterpret_cast<sockaddr*>(&address), size) == 0 && ::listen(listener, 4) == 0);
    ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size);
    const auto port = std::to_string(ntohs(address.sin_port));
    ::setenv("GHN_TEST_SECRET", "x", 1);
    const auto said = [](const std::string& command) {
        std::array<char, 200> text{};
        std::FILE* pipe = ::popen(command.c_str(), "r");
        const auto n = std::fread(text.data(), 1, text.size() - 1, pipe);
        ::pclose(pipe);
        return std::string(text.data(), n);
    };
    CHECK(starts_with(said(std::filesystem::canonical("/proc/self/exe").string() + " sandbox-probe " + port), "network files environment"));
    std::string sealed;
    for (const auto& word : sealed_command("/usr/bin/bwrap", {"sandbox-probe", port})) sealed += "'" + word + "' ";
    CHECK_EQ(said(sealed), std::string("ran\n"));
    ::close(listener);

    SealedPages real;
    const PageReader pages(real);
    CHECK_EQ(pages.barrier("text/html", "<div class='g-recaptcha'></div>"), std::string("challenge_not_solved"));
    real.limits.memory_mib = 256;
    const PageReader small(real);
    try { small.barrier("text/html", "x"); small.sitemap(std::string(120u << 20, ' '), "https://site.test/map.xml", 1 << 20, 10); CHECK(false); }
    catch (const std::exception&) {}
    CHECK_EQ(small.barrier("text/html", "<p>on it goes</p>"), std::string(""));
}
