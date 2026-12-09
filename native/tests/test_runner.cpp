// The runner over a fake transport: ids identical to the Python core, conversations growing
// across revisits (incremental 5ch reads, whole snapshots), post items once, the terms gate
// before any request, rude mode recorded, blocks held, unchanged pages emitting nothing.
#include <algorithm>
#include <map>

#include "fetch.hpp"
#include "item.hpp"
#include "pace.hpp"
#include "policy.hpp"
#include "runner.hpp"
#include "spec.hpp"
#include "state.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

std::string temp_dir();
static const std::string kFix = GHN_FIXTURES;

struct FakeTransport : Transport {
    std::map<std::string, Response> pages;
    std::vector<std::string> calls;
    std::vector<FetchRequest> requests;
    Response get(const FetchRequest& req) override {
        calls.push_back(req.url);
        requests.push_back(req);
        Response r;
        r.url = req.url;
        r.final_url = req.url;
        auto it = pages.find(req.url);
        if (it == pages.end()) {
            r.status = 404;
            r.headers["content-type"] = "text/html";
            return r;
        }
        r = it->second;
        r.url = req.url;
        if (r.final_url.empty()) r.final_url = req.url;
        return r;
    }
    std::string impersonation(const std::string& profile) const override { return profile; }
    void page(const std::string& url, const std::string& body, const std::string& type = "text/html; charset=utf-8", int status = 200) {
        Response r;
        r.status = status;
        r.headers["content-type"] = type;
        r.body = body;
        pages[url] = r;
    }
    int count(const std::string& url) const { return static_cast<int>(std::count(calls.begin(), calls.end(), url)); }
};

struct Harness {
    std::string dir = temp_dir();
    double clock = 1796808000.0;  // 2026-12-09T09:20:00Z
    State state{dir + "/state", true};
    Pacer pacer{state, 4, [this] { return clock; }, [this](double s) { clock += s; }, 11, 1e9};
    Decisions decisions;
    FakeTransport net;
    std::shared_ptr<RobotsCache> robots = std::make_shared<RobotsCache>();
    Harness() { decisions.load_file(kFix + "/decisions.toml"); }
    RunResult run(const Spec& spec) {
        RunnerOptions o;
        o.egress = "test-node";
        o.robots = robots;
        Runner r(net, state, pacer, decisions, o);
        return r.run(spec, utc_stamp(clock));
    }
};

std::vector<const json::Value*> of_kind(const RunResult& r, const std::string& kind) {
    std::vector<const json::Value*> out;
    for (const auto& it : r.items)
        if (it.find("watch")->str("item_kind") == kind) out.push_back(&it);
    return out;
}

TEST(a_5ch_board_becomes_conversations_with_the_python_ids) {
    Harness h;
    h.net.page("https://mevius.5ch.io/robots.txt", "User-agent: *\nDisallow: /test/\n", "text/plain");
    h.net.page("https://mevius.5ch.io/army/subback.html", read_file(kFix + "/fivech_subback.html"));
    h.net.page("https://mevius.5ch.io/test/read.cgi/army/1700000001/", read_file(kFix + "/fivech_thread.html"));
    Spec spec = load_spec_file(kFix + "/fivech_v2.toml");
    RunResult r = h.run(spec);
    auto threads = of_kind(r, "forum_thread");
    auto posts = of_kind(r, "forum_post");
    CHECK_EQ(threads.size(), size_t(1));
    CHECK_EQ(posts.size(), size_t(3));
    const json::Value& t = *threads[0];
    CHECK_EQ(t.str("item_id"), std::string("forum_web.fivech.e024bdf141ac7ef7400527bc099c4339"));  // Python's id
    CHECK_EQ(t.integer("version"), 1);
    CHECK_EQ(t.str("url"), std::string("https://mevius.5ch.io/test/read.cgi/army/1700000001/"));
    // the l50 list link was read as the whole thread, never the l50 view
    CHECK_EQ(h.net.count("https://mevius.5ch.io/test/read.cgi/army/1700000001/l50"), 0);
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
    CHECK_EQ(p3.find("thread")->str("parent_id"), std::string("army/1700000001#1"));
    CHECK_EQ(p3.find("thread")->str("root_id"), std::string("army/1700000001#1"));
    CHECK_EQ(p3.find("context")->find("answered")->size(), size_t(2));
    CHECK_EQ(p3.find("context")->find("opening")->str("title"), std::string("【合成】防衛費の議論が続く"));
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
    h.net.page("https://mevius.5ch.io/robots.txt", "", "text/plain", 404);
    h.net.page("https://mevius.5ch.io/army/subback.html", read_file(kFix + "/fivech_subback.html"));
    h.net.page("https://mevius.5ch.io/test/read.cgi/army/1700000001/", read_file(kFix + "/fivech_thread.html"));
    Spec spec = load_spec_file(kFix + "/fivech_v2.toml");
    h.run(spec);
    h.clock += 1900;  // past the first revisit (1800 s)
    h.net.page("https://mevius.5ch.io/test/read.cgi/army/1700000001/4-n", read_file(kFix + "/fivech_thread_4n.html"));
    RunResult r = h.run(spec);
    CHECK_EQ(h.net.count("https://mevius.5ch.io/test/read.cgi/army/1700000001/4-n"), 1);
    CHECK_EQ(h.net.count("https://mevius.5ch.io/test/read.cgi/army/1700000001/"), 1);  // the whole thread read once only
    auto threads = of_kind(r, "forum_thread");
    auto posts = of_kind(r, "forum_post");
    CHECK_EQ(threads.size(), size_t(1));
    CHECK_EQ(threads[0]->integer("version"), 2);
    const json::Value& conv = *threads[0]->find("conversation");
    CHECK_EQ(conv.integer("post_count"), 5);              // a whole snapshot, not the delta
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

TEST(a_ptt_page_watch_keeps_the_python_id_and_obeys_robots) {
    Harness h;
    h.net.page("https://www.ptt.cc/robots.txt", "User-agent: *\nContent-Signal: search=yes,ai-train=no,use=reference\nAllow: /\n", "text/plain");
    h.net.page("https://www.ptt.cc/bbs/Gossiping/index.html", read_file(kFix + "/ptt_index.html"));
    h.net.page("https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html", read_file(kFix + "/ptt_article.html"));
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    CHECK_EQ(r.items.size(), size_t(1));
    const json::Value& it = r.items[0];
    CHECK_EQ(it.str("item_id"), std::string("ptt.ptt.44f7098a75f213b624cc4c336e371077"));  // Python's id
    CHECK_EQ(it.find("provenance")->str("robots"), std::string("allowed"));
    CHECK_EQ(it.find("watch")->str("content_signal"), std::string("search=yes,ai-train=no,use=reference"));
    CHECK_EQ(it.find("watch")->str("spec_sha256"), std::string("e660f34bc8bb75c03fcb27904ee47c6663a34d3f55915cd1f596f363ff732607"));
    CHECK(it.str("text").find("203.0.113.7") == std::string::npos);
    CHECK_EQ(it.str("published_at"), std::string("2026-12-31T23:50:00+08:00"));
    // the age-gate cookie went to ptt.cc and nowhere else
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
    int reads = h.net.count("https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html");
    RunResult revisit = h.run(spec);
    CHECK_EQ(h.net.count("https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html"), reads + 1);
    CHECK(revisit.items.empty());
    CHECK_EQ(revisit.receipt.integer("items_unchanged"), 1);
}

TEST(robots_are_obeyed_where_the_decision_says_obey) {
    Harness h;
    h.net.page("https://www.ptt.cc/robots.txt", "User-agent: *\nDisallow: /bbs/\n", "text/plain");
    h.net.page("https://www.ptt.cc/bbs/Gossiping/index.html", read_file(kFix + "/ptt_index.html"));
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    CHECK(r.items.empty());
    CHECK_EQ(h.net.count("https://www.ptt.cc/bbs/Gossiping/index.html"), 0);
    CHECK_EQ(r.receipt.find("refusals")->as_array().at(0).str("reason"), std::string("robots_disallowed"));
}

TEST(no_decision_no_fetch_not_even_robots) {
    Harness h;
    std::string text = replace_all(read_file(kFix + "/ptt_v1.toml"), "www.ptt.cc", "www.undecided.example");
    text = replace_all(text, "www\\.ptt\\.cc", "www\\.undecided\\.example");
    Spec spec = load_spec_toml(text);
    RunResult r = h.run(spec);
    CHECK(h.net.calls.empty());
    CHECK_EQ(r.receipt.find("refusals")->as_array().at(0).str("reason"), std::string("terms_undecided"));
}

TEST(a_block_is_recorded_and_held_never_bypassed) {
    Harness h;
    h.net.page("https://www.ptt.cc/robots.txt", "", "text/plain", 404);
    h.net.page("https://www.ptt.cc/bbs/Gossiping/index.html", "<title>Just a moment...</title>", "text/html", 403);
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    bool blocked = false;
    for (const auto& x : r.receipt.find("refusals")->as_array()) blocked |= x.str("reason") == "blocked";
    CHECK(blocked);
    h.clock += 600;
    size_t before = h.net.calls.size();
    h.run(spec);
    CHECK_EQ(h.net.calls.size(), before);  // the host is held: not asked again inside the hold
}

TEST(a_throttle_cools_the_host_and_the_run_moves_on) {
    Harness h;
    h.net.page("https://www.ptt.cc/robots.txt", "", "text/plain", 404);
    Response r429;
    r429.status = 429;
    r429.headers["retry-after"] = "7200";
    r429.headers["content-type"] = "text/html";
    h.net.pages["https://www.ptt.cc/bbs/Gossiping/index.html"] = r429;
    Spec spec = load_spec_file(kFix + "/ptt_v1.toml");
    RunResult r = h.run(spec);
    bool deferred_or_throttled = false;
    for (const auto& x : r.receipt.find("refusals")->as_array())
        deferred_or_throttled |= x.str("reason") == "throttled" || x.str("reason") == "deferred";
    CHECK(deferred_or_throttled);
    CHECK(h.state.host("www.ptt.cc").cooldown_until >= h.clock + 7000);  // the Retry-After deadline is persisted
}

TEST(a_ptt_conversation_on_the_native_core) {
    Harness h;
    h.net.page("https://www.ptt.cc/robots.txt", "", "text/plain", 404);
    h.net.page("https://www.ptt.cc/bbs/Gossiping/index.html", read_file(kFix + "/ptt_index.html"));
    h.net.page("https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html", read_file(kFix + "/ptt_article.html"));
    Spec spec = load_spec_file(kFix + "/ptt_v2.toml");
    RunResult r = h.run(spec);
    auto threads = of_kind(r, "forum_post");  // the PTT spec's item_kind for the article
    CHECK(!r.items.empty());
    const json::Value& conv_item = r.items[0];
    CHECK_EQ(conv_item.str("item_id"), std::string("ptt.ptt.44f7098a75f213b624cc4c336e371077"));  // same id as the page watch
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
    h.net.page("https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html", html);
    RunResult r2 = h.run(spec);
    CHECK_EQ(r2.items.size(), size_t(2));
    CHECK_EQ(r2.items[0].integer("version"), 2);
    CHECK_EQ(r2.items[1].find("author")->str("id"), std::string("pusherC"));
}
