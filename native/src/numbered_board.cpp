#include "forum.hpp"
#include "forum_markup.hpp"

#include <algorithm>
#include <map>
#include <set>

#include "dates.hpp"
#include "html.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

using namespace forum_markup;

struct NumberedReply {
    std::string thread_key;
    std::string host;
    std::string thread_url;
    std::map<const xmlNode*, std::string> substitutions;
    std::string quoted_id;
    std::string quoted_url;

    // A marker with an explicit cross-thread target is link evidence, not a local reply.
    bool cross_thread(xmlNode* anchor, const std::string& link, const std::string& label) {
        auto linked_host = public_http_host(link);
        if (linked_host.empty()) return false;  // A text marker can have a script-only anchor.
        if (linked_host != host) {
            substitutions.emplace(anchor, " ");
            return true;
        }
        const auto parsed = url_split(link);
        static const Regex path(R"(\A/test/read\.cgi/([a-z0-9]+)/([0-9]{9,10})(?:/([0-9]{1,4}))?/?\z)");
        static const Regex number(R"(\A[0-9]{1,4}\z)");
        auto target = path.search(parsed.path);
        if (!target || parsed.has_query) return false;
        const auto thread = target->group(1) + "/" + target->group(2);
        auto position = target->group(3);
        if (position.empty() && number.search(parsed.fragment)) position = parsed.fragment;
        const int post = position.empty() ? 0 : std::stoi(position);
        if (thread != thread_key) {
            substitutions.emplace(anchor, " ");
            if (quoted_id.empty() && post > 0) {
                quoted_id = thread + "#" + std::to_string(post);
                quoted_url = link;
            }
            return true;
        }
        if (post > 0) {
            const auto stated = reply_refs(label, 0);
            if (stated.empty() || stated.front() != post)
                substitutions.emplace(anchor, " >>" + std::to_string(post) + " ");
        }
        return false;
    }
};

class NumberedBoard final : public ForumAdapter {
public:
    std::string thread_url(const std::string& url) const override {
        static const Regex path(R"(\A(https?://[^/]+/test/read\.cgi/[a-z0-9]+/[0-9]{9,10})(?=[/#?]|\z))");
        if (auto matched = path.search(url)) return canonical_url(matched->group(1) + "/");
        return canonical_url(url);
    }

    std::optional<std::string> numbered_tail(const std::string& thread, int from) const override {
        if (from <= 1) return std::nullopt;
        return thread + std::to_string(from) + "-n";
    }

    std::optional<int> listed_posts(const std::string& link_text) const override {
        static const Regex count(R"(\(([0-9]{1,5})\)\s*\z)");  // "12: title (715)"
        if (auto matched = count.search(link_text)) return std::stoi(matched->group(1));
        return std::nullopt;
    }

    Conversation read(const std::string& html, const std::string& url, const std::string& zone, bool,
                      const MediaRecipe* media) const override;
};

Conversation NumberedBoard::read(const std::string& html, const std::string& url, const std::string& zone, bool,
                                 const MediaRecipe* media) const {
    Conversation c;
    c.layout = ForumLayout::numbered_board;
    c.canonical_url = thread_url(url);
    static const Regex key("/test/read\\.cgi/([a-z0-9]+)/(\\d{9,10})/");
    auto m = key.search(c.canonical_url);
    if (!m) throw ForumError("invalid numbered board thread URL: " + url);
    c.board = m->group(1);
    c.thread_key = c.board + "/" + m->group(2);
    const auto host = url_host(c.canonical_url);
    HtmlDoc doc(html);
    c.title = doc.read({"h1#threadtitle"});
    if (c.title.empty()) c.title = doc.read({"title"});
    std::vector<xmlNode*> nodes;
    if (xmlNode* root = doc.root())
        collect(
            root, [](xmlNode* n) { return tag_of(n) == "div" && has_class(n, "post") && !attr(n, "data-id").empty(); },
            nodes);
    for (xmlNode* node : nodes) {
        ForumPost p;
        try {
            p.n = std::stoi(attr(node, "data-id"));
        } catch (...) {
            continue;
        }
        if (p.n < 1) continue;
        p.key = std::to_string(p.n);
        xmlNode* name = first_descendant(node, [](xmlNode* n) { return has_class(n, "postusername"); });
        std::string raw_name = name ? collapse(text_of(name)) : "";
        std::string uid = attr(node, "data-userid");
        if (uid.empty()) {
            if (xmlNode* u = first_descendant(node, [](xmlNode* n) { return has_class(n, "uid"); }))
                uid = collapse(text_content(u));
        }
        static const Regex id_re("ID:([A-Za-z0-9+/._-]+)");
        std::string daily;
        if (auto im = id_re.search(uid)) daily = im->group(1);
        p.author = parse_board_name(raw_name, daily);
        if (xmlNode* t = first_descendant(node, [](xmlNode* n) { return tag_of(n) == "time"; })) {
            std::string dt = attr(t, "datetime");
            if (dt.empty()) dt = collapse(text_content(t));
            if (auto d = parse_date(dt, zone)) p.posted_at = d->iso;
            if (p.n == 1) c.published_raw = dt;
        }
        xmlNode* content = first_descendant(node, [](xmlNode* n) { return has_class(n, "post-content"); });
        p.text = content ? text_of(content) : "";
        NumberedReply markup{c.thread_key, host, c.canonical_url, {}, {}, {}};
        p.links = post_links(content, url, [&](xmlNode* anchor, const auto& href, const auto& text) {
            return markup.cross_thread(anchor, url_join(markup.thread_url, href), text);
        });
        if (content && media && media->capture) p.media = find_media(doc, url, *media, p.links, content);
        append_http_links(p.links, plain_http_links(p.text), 50);
        p.replies_to = reply_refs(p.text, p.n);
        if (!markup.substitutions.empty()) {
            auto revised = reply_refs(text_of(content,
                                              [&](const xmlNode* node) -> std::optional<std::string> {
                                                  const auto part = markup.substitutions.find(node);
                                                  if (part == markup.substitutions.end()) return std::nullopt;
                                                  return part->second;
                                              }),
                                      p.n);
            p.replies_from_markup = revised != p.replies_to;
            p.replies_to = std::move(revised);
        }
        p.quoted_id = std::move(markup.quoted_id);
        p.quoted_url = std::move(markup.quoted_url);
        p.deleted = p.text == "あぼーん" || raw_name == "あぼーん";
        c.posts.push_back(std::move(p));
    }
    std::sort(c.posts.begin(), c.posts.end(), [](const ForumPost& a, const ForumPost& b) { return a.n < b.n; });
    c.posts.erase(
        std::unique(c.posts.begin(), c.posts.end(), [](const ForumPost& a, const ForumPost& b) { return a.n == b.n; }),
        c.posts.end());
    if (!c.posts.empty() && c.posts.front().n == 1) c.published_at = c.posts.front().posted_at;
    if (!c.posts.empty() && c.posts.back().n >= 1000) c.closed = true;
    if (html.find("過去ログ倉庫に格納されています") != std::string::npos ||
        html.find("このスレッドは過去ログ") != std::string::npos)
        c.closed = true;
    return c;
}

}  // namespace

const ForumAdapter& numbered_board() {
    static const NumberedBoard adapter;
    return adapter;
}

ForumAuthor parse_board_name(const std::string& raw_name, const std::string& daily_id) {
    ForumAuthor a;
    a.daily_id = daily_id;
    std::string name = py_strip(raw_name);
    static const Regex trip("◆\\s*([A-Za-z0-9./+]{8,12})");
    if (auto t = trip.search(name)) {
        a.trip = "◆" + t->group(1);
        name = py_strip(name.substr(0, t->start) + name.substr(t->end));
    }
    if (ends_with(name, "★")) {
        a.cap = true;
    }
    a.name = name;
    if (name.find("名無し") != std::string::npos) a.anonymous = true;
    return a;
}

}  // namespace ghn
