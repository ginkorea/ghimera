// Forums as conversations: 5ch and PTT read whole, reply edges, authors, growth.
#include "forum.hpp"
#include "testing.hpp"
#include "util.hpp"

using namespace ghn;

static const std::string kFix = GHN_FIXTURES;

TEST(reply_refs_read_ranges_lists_and_full_width) {
    CHECK(reply_refs(">>1 乙", 5) == std::vector<int>({1}));
    CHECK(reply_refs(">>2-4", 9) == std::vector<int>({2, 3, 4}));
    CHECK(reply_refs(">>3,5 >>3", 9) == std::vector<int>({3, 5}));
    CHECK(reply_refs("＞＞１２ それ", 20) == std::vector<int>({12}));
    CHECK(reply_refs(">>7", 5).empty());          // never a later post
    CHECK(reply_refs(">>1-1000", 0).size() == 21);  // a range is bounded
    CHECK(reply_refs("no refs", 3).empty());
}

TEST(five_ch_names_trips_caps_and_defaults) {
    ForumAuthor a = parse_board_name("合成太郎◆AbCdEf12", "Zz99Yy88");
    CHECK_EQ(a.trip, std::string("◆AbCdEf12"));
    CHECK_EQ(a.name, std::string("合成太郎"));
    CHECK(!a.anonymous);
    ForumAuthor c = parse_board_name("合成記者 ★", "x");
    CHECK(c.cap);
    CHECK(parse_board_name("名無しさん", "x").anonymous);
}

TEST(numbered_board_and_bbs_dialects_share_adapters_but_do_not_import_account_namespaces) {
    const auto& numbered = forum_adapter("numbered_board");
    CHECK(&numbered == &forum_adapter("5ch"));
    CHECK(&forum_adapter("bbs_article") == &forum_adapter("ptt"));
    CHECK(board_dialect("numbered_board")->author_scope.empty());
    CHECK(board_dialect("bbs_article")->author_scope.empty());
    CHECK(!board_dialect("unregistered"));
    const auto page = numbered.read(read_file(kFix + "/fivech_thread.html"),
                                    "https://board.test/test/read.cgi/fixture/1700000001/l50", "Asia/Tokyo");
    CHECK(page.layout == ForumLayout::numbered_board);
    CHECK_EQ(page.posts.size(), size_t(3));
    CHECK_EQ(page.canonical_url, "https://board.test/test/read.cgi/fixture/1700000001/");
}

TEST(a_5ch_thread_is_read_as_one_conversation) {
    Conversation c = forum_adapter("5ch").read(read_file(kFix + "/fivech_thread.html"),
                                                "https://forum.fivech.test/test/read.cgi/fixture/1700000001/l50", "Asia/Tokyo");
    CHECK_EQ(c.canonical_url, std::string("https://forum.fivech.test/test/read.cgi/fixture/1700000001/"));
    CHECK_EQ(c.thread_key, std::string("fixture/1700000001"));
    CHECK_EQ(c.title, std::string("【合成】港の工事の議論が続く"));
    CHECK_EQ(c.posts.size(), size_t(3));
    CHECK_EQ(c.posts[0].author.daily_id, std::string("Abc12345"));
    CHECK(c.posts[0].author.cap);
    CHECK_EQ(c.posts[0].posted_at, std::string("2026-12-09T18:17:20+09:00"));
    CHECK_EQ(c.posts[0].links.size(), size_t(1));
    CHECK_EQ(c.posts[0].links[0], std::string("https://example.invalid/article/1"));  // the redirector unwrapped
    CHECK(c.posts[1].replies_to == std::vector<int>({1}));
    CHECK(c.posts[2].replies_to == std::vector<int>({1, 2}));
    CHECK_EQ(c.posts[2].author.trip, std::string("◆AbCdEf12"));
    CHECK(c.posts[1].author.anonymous);
    CHECK(!c.closed);
    for (const auto& p : c.posts)
        for (const auto& l : p.links) CHECK(l.find("email-protection") == std::string::npos);  // the mail field is never read
    std::string t = transcript(c);
    CHECK(t.find(">>2 名無しさん ID:Qd3xP0aa") != std::string::npos);
    CHECK(c.posts[0].digest() != c.posts[1].digest());
}

TEST(a_5ch_incremental_page_holds_only_the_new_posts) {
    const auto& fivech = forum_adapter("5ch");
    const std::string url = "https://forum.fivech.test/test/read.cgi/fixture/1700000001/";
    CHECK_EQ(fivech.numbered_tail(url, 4).value_or(""),
             std::string("https://forum.fivech.test/test/read.cgi/fixture/1700000001/4-n"));
    CHECK(!fivech.numbered_tail(url, 1));
    CHECK_EQ(fivech.thread_url(url + "4-n"), url);
    Conversation c = fivech.read(read_file(kFix + "/fivech_thread_4n.html"), url + "4-n", "Asia/Tokyo");
    CHECK_EQ(c.posts.size(), size_t(2));
    CHECK_EQ(c.posts[0].n, 4);
    CHECK(c.posts[1].replies_to == std::vector<int>({2, 3}));
}

TEST(a_5ch_post_keeps_web_links_and_telephone_anchor_text) {
    const std::string url = "https://forum.fivech.test/test/read.cgi/fixture/1700000001/";
    const auto original = read_file(kFix + "/fivech_thread.html");
    const auto html = replace_all(original, "合成ニュースの本文。",
        R"(合成ニュースの本文。<a href="tel:123">Call the desk</a>
        <a href="https://example.invalid:8443/report">Archive</a>
        <a href="https://example.invalid/with space">Malformed</a>)");
    auto thread = forum_adapter("5ch").read(html, url, "Asia/Tokyo");
    const auto& links = thread.posts.front().links;
    CHECK(links == std::vector<std::string>({"https://example.invalid:8443/report", "https://example.invalid/article/1"}));
    CHECK(thread.posts.front().text.find("Call the desk") != std::string::npos);
    CHECK(thread.posts[1].replies_to == std::vector<int>({1}));
}

TEST(a_5ch_post_keeps_fragments_in_authored_links) {
    const std::string url = "https://forum.fivech.test/test/read.cgi/fixture/1700000001/";
    const auto original = read_file(kFix + "/fivech_thread.html");
    const auto html = replace_all(original, "合成ニュースの本文。",
        R"(<a href="/reports/story#background">Background</a>
        <a href="http://jump.5ch.io/?https://example.invalid/article/1#method">Methods</a>
        <a href="https://example.invalid/article/1#results">Results</a>
        <a href="#1">Jump within the thread</a>)");
    const auto& fivech = forum_adapter("5ch");
    const auto thread = fivech.read(html, url, "Asia/Tokyo");
    CHECK(thread.posts[0].links == std::vector<std::string>({
        "https://forum.fivech.test/reports/story#background",
        "https://example.invalid/article/1#method", "https://example.invalid/article/1#results",
        "https://example.invalid/article/1"}));
    CHECK(thread.posts[1].replies_to == std::vector<int>({1}));
    CHECK(thread.posts[1].links.empty());
    const auto corrected = fivech.read(replace_all(html, "#results", "#appendix"), url, "Asia/Tokyo");
    CHECK_EQ(thread.posts[0].text, corrected.posts[0].text);
    CHECK(thread.posts[0].digest() != corrected.posts[0].digest());
}

TEST(a_5ch_reply_marker_can_point_to_a_different_post_than_its_label) {
    const auto& fivech = forum_adapter("5ch");
    const std::string url = "https://forum.fivech.test/test/read.cgi/fixture/1700000001/";
    const auto original = read_file(kFix + "/fivech_thread.html");
    const auto current = original.find("<div id=\"3\"");
    CHECK(current != std::string::npos);
    const auto prefix = original.substr(0, current);
    auto old = fivech.read(original, url, "Asia/Tokyo");
    auto html = prefix + replace_all(original.substr(current), "/1700000001/1#1", "/1700000001/2#2");
    auto corrected = fivech.read(html, url, "Asia/Tokyo");
    CHECK_EQ(corrected.posts[2].text, old.posts[2].text);
    CHECK(corrected.posts[2].replies_to == std::vector<int>({2}));
    CHECK(corrected.posts[2].quoted_id.empty());
    CHECK(corrected.posts[2].digest() != old.posts[2].digest());
    html = prefix + replace_all(original.substr(current), "/1700000001/1#1", "/1700000002#９");
    auto unnumbered = fivech.read(html, url, "Asia/Tokyo");
    CHECK(unnumbered.posts[2].replies_to == std::vector<int>({2}));
    CHECK(unnumbered.posts[2].quoted_id.empty());
}

TEST(a_ptt_post_keeps_safe_authored_fragments) {
    const auto& ptt = forum_adapter("ptt");
    const std::string url = "https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html";
    auto html = replace_all(read_file(kFix + "/ptt_article.html"), "這是合成的回覆內文。",
        R"(<a href="https://example.invalid/article#evidence">Evidence</a>
        <a href="https://example.invalid/address#203.0.113.7">Sensitive detail</a>
        <a href="https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html#post">Article navigation</a>)");
    html = replace_all(html, "真的</span>",
        R"(<a href="https://example.invalid/article#reply">Reply citation</a></span>)");
    const auto thread = ptt.read(html, url, "Asia/Taipei", true);
    CHECK(thread.posts[0].links == std::vector<std::string>({"https://example.invalid/article#evidence"}));
    CHECK(thread.posts[1].links == std::vector<std::string>({"https://example.invalid/article#reply"}));
    CHECK(thread.posts[1].replies_to == std::vector<int>({0}));
    CHECK(!thread.posts[0].origin_metadata.empty());
    CHECK(!thread.posts[1].origin_metadata.empty());
    CHECK(thread.posts[0].text.find("203.0.113.7") == std::string::npos);
    CHECK(thread.posts[1].text.find("198.51.100.4") == std::string::npos);
}

TEST(a_ptt_article_and_its_pushes_are_one_conversation) {
    const auto& ptt = forum_adapter("ptt");
    const std::string url = "https://forum.ptt.test/bbs/FixtureBoard/M.1798000000.A.ABC.html";
    CHECK(!ptt.numbered_tail(url, 4));
    CHECK_EQ(ptt.thread_url(url + "#comment"), url);
    Conversation c = ptt.read(read_file(kFix + "/ptt_article.html"), url, "Asia/Taipei");
    CHECK_EQ(c.thread_key, std::string("FixtureBoard/M.1798000000.A.ABC"));
    CHECK_EQ(c.posts.size(), size_t(4));
    const ForumPost& article = c.posts[0];
    CHECK_EQ(article.n, 0);
    CHECK_EQ(article.author.user_id, std::string("synth01"));
    CHECK_EQ(article.author.nickname, std::string("合成人"));
    CHECK(article.text.find("203.0.113.7") == std::string::npos);  // the poster's IP is never kept
    CHECK(article.text.find("[ip]") != std::string::npos);
    CHECK(article.text.find("真的") == std::string::npos);        // pushes are posts, not article text
    CHECK_EQ(c.answers_title, std::string("[問卦] 合成的問題"));
    CHECK_EQ(c.quoted_author, std::string("synth00"));
    CHECK_EQ(c.posts[1].push_tag, std::string("推"));
    CHECK_EQ(c.posts[1].author.user_id, std::string("pusherA"));
    CHECK_EQ(c.posts[1].text, std::string("真的"));
    CHECK_EQ(c.posts[1].posted_at, std::string("2026-12-31T23:55:00+08:00"));
    CHECK_EQ(c.posts[2].posted_at, std::string("2027-01-01T00:01:00+08:00"));  // the year turns with the pushes
    CHECK(c.posts[1].replies_to == std::vector<int>({0}));
    CHECK(starts_with(c.posts[1].key, "c"));
    CHECK(c.posts[1].key != c.posts[3].key);
    for (const auto& p : c.posts) CHECK(p.text.find("198.51.100.4") == std::string::npos);
    // a push's key does not depend on its position: deleting an earlier push renumbers nothing
    std::string html = read_file(kFix + "/ptt_article.html");
    size_t first = html.find("<div class=\"push\">");
    size_t end = html.find("</div>", first) + 6;
    Conversation shorter = ptt.read(html.substr(0, first) + html.substr(end), url, "Asia/Taipei");
    CHECK_EQ(shorter.posts[1].key, c.posts[2].key);
}

TEST(a_5ch_board_count_is_the_last_number_in_its_link) {
    const auto& fivech = forum_adapter("5ch");
    CHECK_EQ(fivech.listed_posts("1: さとう ★11  (715)").value(), 715);
    CHECK_EQ(fivech.listed_posts("2: 合成 (3) (10) ").value(), 10);
    CHECK(!fivech.listed_posts("3: 合成 (仮)").has_value());
    CHECK(!fivech.listed_posts("").has_value());
    CHECK(!forum_adapter("ptt").listed_posts("Re: 合成 (12)").has_value());
}
