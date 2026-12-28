// Forums read as whole conversations (docs/FORUM-CONVERSATIONS.md): every post in order, the reply
// graph, authors and daily IDs, and growth across versions.
#pragma once
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "media.hpp"
#include "spec.hpp"

namespace ghn {

enum class ForumLayout { selectors, numbered_board, bbs_article };

struct ForumAuthor {
    std::string name;        // as typed / displayed ("" for none)
    std::string user_id;     // BBS account id
    std::string nickname;    // BBS nickname
    std::string trip;        // ◆trip
    std::string daily_id;    // ID:xxxx (per board, per day)
    bool cap = false;        // ★ (site-issued handle)
    bool anonymous = false;  // the board's default name
};

struct ForumPost {
    int n = 0;        // Response number, with BBS 0 = article, 1.. pushes in order
    std::string key;  // stable per conversation: "5" or "c<digest16>" (BBS push), "0" article
    ForumAuthor author;
    std::string posted_at;  // ISO with offset, or ""
    std::string text;
    std::vector<int> replies_to;  // post numbers it answers
    std::string quoted_id;        // explicit provider post ID in another thread
    std::string quoted_url;
    bool replies_from_markup = false;
    std::vector<std::string> links;
    std::vector<MediaPosition> media;
    std::string push_tag;                      // BBS 推 / 噓 / →
    std::vector<std::string> origin_metadata;  // BBS footer lines or the push metadata cell, restricted delivery only
    bool deleted = false;
    std::vector<std::string> reply_ids;  // selectors dialect: the ids it answers, numbered by the runner
    std::string permalink;
    std::vector<std::pair<std::string, long long>> counts;  // votes and the like, as read
    std::string digest() const;                             // content digest of this post
    json::Value to_json(ForumLayout layout, const std::string& thread_key) const;
};

struct Conversation {
    ForumLayout layout = ForumLayout::selectors;
    std::string board, thread_key, canonical_url, title;
    std::vector<ForumPost> posts;  // in order
    bool closed = false;
    std::string answers_title;  // BBS "Re:" article: the title it answers
    std::string quoted_author;  // BBS "※ 引述《…》之銘言"
    std::string published_raw;  // the opener's date as written
    std::string published_at;
};

class ForumError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Dialects describe read targets and parse responses. The runner owns fetching and commits.
class ForumAdapter {
public:
    virtual ~ForumAdapter() = default;
    virtual std::string thread_url(const std::string& url) const = 0;
    // Where a thread's posts are read from, when that is not the thread's own page.
    virtual std::string read_url(const std::string& thread) const { return thread; }
    // The page after this one ("" when this is the last). `number` is this page's position, from 0.
    virtual std::string next_page(const std::string&, const std::string&, const std::string&, int) const { return ""; }
    virtual int pages_per_visit() const { return 1; }
    // A numbered tail is usable only after the runner has stored the full prefix.
    virtual std::optional<std::string> numbered_tail(const std::string&, int) const { return std::nullopt; }
    // The post count a board list shows beside a thread's title.
    virtual std::optional<int> listed_posts(const std::string&) const { return std::nullopt; }
    virtual Conversation read(const std::string& utf8_html, const std::string& url, const std::string& timezone,
                              bool retain_origin = false, const MediaRecipe* media = nullptr) const = 0;
};

struct BoardDialect {
    std::string_view name;
    ForumLayout layout;
    // Existing author identities keep their historic scope. New boards use the host.
    std::string_view author_scope;
    const ForumAdapter& (*reader)();
};

const ForumAdapter& numbered_board();
const ForumAdapter& bbs_article();
const BoardDialect* board_dialect(std::string_view name);
const ForumAdapter& forum_adapter(std::string_view dialect);
// The reader for a site whose forum is described by [sites.thread]. `site` must outlive it.
std::unique_ptr<ForumAdapter> recipe_forum(const Site& site);
// Parse >>N, >>N-M, >>N,M references (bounded, only earlier posts).
std::vector<int> reply_refs(const std::string& text, int own_n);
// Numbered board author line: "名無し三等兵", "合成記者 ★", "名前◆AbCdEf12".
ForumAuthor parse_board_name(const std::string& raw_name, const std::string& daily_id);
// The default (anonymous) names of a thread: names containing 名無し, or the dominant trip-less name.
void mark_anonymous(std::vector<ForumPost>& posts);
// Transcript text of a conversation, every post in order (the conversation item's text).
std::string transcript(const Conversation& c);

}  // namespace ghn
