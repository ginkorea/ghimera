// Forums read as whole conversations (docs/FORUM-CONVERSATIONS.md): every post in order, the reply
// graph, authors and daily IDs, and growth across versions. Dialects: 5ch and PTT.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"

namespace ghn {

struct ForumAuthor {
    std::string name;       // as typed / displayed ("" for none)
    std::string user_id;    // PTT account id
    std::string nickname;   // PTT nickname
    std::string trip;       // 5ch ◆trip
    std::string daily_id;   // 5ch ID:xxxx (per board, per day)
    bool cap = false;       // 5ch ★ (site-issued handle)
    bool anonymous = false; // the board's default name
};

struct ForumPost {
    int n = 0;                     // 5ch response number; PTT: 0 = article, 1.. pushes in order
    std::string key;               // stable per conversation: "5" (5ch) or "c<digest16>" (PTT push), "0" article
    ForumAuthor author;
    std::string posted_at;         // ISO with offset, or ""
    std::string text;
    std::vector<int> replies_to;   // post numbers it answers
    std::vector<std::string> links;
    std::string push_tag;          // PTT 推 / 噓 / →
    bool deleted = false;
    std::string digest() const;    // content digest of this post
    json::Value to_json(const std::string& platform, const std::string& thread_key) const;
};

struct Conversation {
    std::string platform;       // 5ch | ptt
    std::string board, thread_key, canonical_url, title;
    std::vector<ForumPost> posts;  // in order
    bool closed = false;
    std::string answers_title;     // PTT "Re:" article: the title it answers
    std::string quoted_author;     // PTT "※ 引述《…》之銘言"
    std::string published_raw;     // the opener's date as written
    std::string published_at;
};

class ForumError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Read one page of a conversation. For 5ch an incremental page (/<from>-n) holds only new posts.
Conversation read_conversation(const std::string& dialect, const std::string& utf8_html, const std::string& url,
                               const std::string& timezone);
// The canonical thread URL (5ch: /test/read.cgi/<board>/<key>/; PTT: the article URL).
std::string conversation_url(const std::string& dialect, const std::string& url);
// 5ch: the URL that returns posts from `from` on, without post 1 ("/<from>-n").
std::string incremental_url(const std::string& dialect, const std::string& canonical, int from);
// Parse >>N, >>N-M, >>N,M references (bounded, only earlier posts).
std::vector<int> reply_refs(const std::string& text, int own_n);
// Five-ch author line: "名無し三等兵", "合成記者 ★", "名前◆AbCdEf12".
ForumAuthor parse_5ch_name(const std::string& raw_name, const std::string& daily_id);
// The default (anonymous) names of a thread: names containing 名無し, or the dominant trip-less name.
void mark_anonymous(std::vector<ForumPost>& posts);
// Transcript text of a conversation, every post in order (the conversation item's text).
std::string transcript(const Conversation& c);

}  // namespace ghn
