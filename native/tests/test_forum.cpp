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
    ForumAuthor a = parse_5ch_name("合成太郎◆AbCdEf12", "Zz99Yy88");
    CHECK_EQ(a.trip, std::string("◆AbCdEf12"));
    CHECK_EQ(a.name, std::string("合成太郎"));
    CHECK(!a.anonymous);
    ForumAuthor c = parse_5ch_name("合成記者 ★", "x");
    CHECK(c.cap);
    CHECK(parse_5ch_name("名無し三等兵", "x").anonymous);
}

TEST(a_5ch_thread_is_read_as_one_conversation) {
    Conversation c = read_conversation("5ch", read_file(kFix + "/fivech_thread.html"),
                                       "https://mevius.5ch.io/test/read.cgi/army/1700000001/l50", "Asia/Tokyo");
    CHECK_EQ(c.canonical_url, std::string("https://mevius.5ch.io/test/read.cgi/army/1700000001/"));
    CHECK_EQ(c.thread_key, std::string("army/1700000001"));
    CHECK_EQ(c.title, std::string("【合成】防衛費の議論が続く"));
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
    CHECK(t.find(">>2 名無し三等兵 ID:Qd3xP0aa") != std::string::npos);
    CHECK(c.posts[0].digest() != c.posts[1].digest());
}

TEST(a_5ch_incremental_page_holds_only_the_new_posts) {
    CHECK_EQ(incremental_url("5ch", "https://mevius.5ch.io/test/read.cgi/army/1700000001/", 4),
             std::string("https://mevius.5ch.io/test/read.cgi/army/1700000001/4-n"));
    CHECK_EQ(conversation_url("5ch", "https://mevius.5ch.io/test/read.cgi/army/1700000001/4-n"),
             std::string("https://mevius.5ch.io/test/read.cgi/army/1700000001/"));
    Conversation c = read_conversation("5ch", read_file(kFix + "/fivech_thread_4n.html"),
                                       "https://mevius.5ch.io/test/read.cgi/army/1700000001/4-n", "Asia/Tokyo");
    CHECK_EQ(c.posts.size(), size_t(2));
    CHECK_EQ(c.posts[0].n, 4);
    CHECK(c.posts[1].replies_to == std::vector<int>({2, 3}));
}

TEST(a_ptt_article_and_its_pushes_are_one_conversation) {
    Conversation c = read_conversation("ptt", read_file(kFix + "/ptt_article.html"),
                                       "https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html", "Asia/Taipei");
    CHECK_EQ(c.thread_key, std::string("Gossiping/M.1798000000.A.ABC"));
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
    Conversation shorter = read_conversation("ptt", html.substr(0, first) + html.substr(end),
                                             "https://www.ptt.cc/bbs/Gossiping/M.1798000000.A.ABC.html", "Asia/Taipei");
    CHECK_EQ(shorter.posts[1].key, c.posts[2].key);
}
