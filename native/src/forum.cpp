#include "forum.hpp"

#include <functional>
#include <libxml/tree.h>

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

const Regex& ip_re() {
    static const Regex re("\\b(?:\\d{1,3}\\.){3}\\d{1,3}\\b");
    return re;
}

std::string unwrap_jump(const std::string& link) {
    // 5ch wraps outbound links in its redirector: http://jump.5ch.io/?https://example.org/
    static const Regex jump("\\Ahttps?://jump\\.5ch\\.(?:io|net)/\\?(https?://.+)\\z");
    if (auto m = jump.search(link)) return m->group(1);
    return link;
}

std::vector<std::string> post_links(xmlNode* content, const std::string& base) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    std::function<void(xmlNode*)> walk = [&](xmlNode* n) {
        if (n->type == XML_ELEMENT_NODE && tag_of(n) == "a") {
            std::string href = py_strip(attr(n, "href"));
            std::string text = collapse(text_content(n));
            bool reply_anchor = starts_with(text, ">>") || starts_with(text, "＞＞");
            if (!href.empty() && !reply_anchor && !starts_with(href, "#") && !starts_with(href, "javascript:") &&
                !starts_with(href, "mailto:") && href.find("/cdn-cgi/l/email-protection") == std::string::npos) {
                std::string u = unwrap_jump(url_defrag(url_join(base, href)));
                if (seen.insert(u).second && out.size() < 50) out.push_back(u);
            }
        }
        for (xmlNode* c = n->children; c; c = c->next) walk(c);
    };
    if (content) walk(content);
    return out;
}

bool has_class(xmlNode* n, const std::string& cls) {
    for (const auto& c : py_split(attr(n, "class")))
        if (c == cls) return true;
    return false;
}

xmlNode* first_descendant(xmlNode* n, const std::function<bool(xmlNode*)>& pred) {
    for (xmlNode* c = n->children; c; c = c->next) {
        if (c->type != XML_ELEMENT_NODE) continue;
        if (pred(c)) return c;
        if (xmlNode* d = first_descendant(c, pred)) return d;
    }
    return nullptr;
}

void collect(xmlNode* n, const std::function<bool(xmlNode*)>& pred, std::vector<xmlNode*>& out) {
    for (xmlNode* c = n->children; c; c = c->next) {
        if (c->type != XML_ELEMENT_NODE) continue;
        if (pred(c)) out.push_back(c);
        else collect(c, pred, out);
    }
}

// ── 5ch ──

Conversation read_5ch(const std::string& html, const std::string& url, const std::string& zone) {
    Conversation c;
    c.platform = "5ch";
    c.canonical_url = conversation_url("5ch", url);
    static const Regex key("/test/read\\.cgi/([a-z0-9]+)/(\\d{9,10})/");
    auto m = key.search(c.canonical_url);
    if (!m) throw ForumError("not a 5ch thread URL: " + url);
    c.board = m->group(1);
    c.thread_key = c.board + "/" + m->group(2);
    HtmlDoc doc(html);
    c.title = doc.read({"h1#threadtitle"});
    if (c.title.empty()) c.title = doc.read({"title"});
    std::vector<xmlNode*> nodes;
    if (xmlNode* root = doc.root())
        collect(root, [](xmlNode* n) { return tag_of(n) == "div" && has_class(n, "post") && !attr(n, "data-id").empty(); }, nodes);
    for (xmlNode* node : nodes) {
        ForumPost p;
        try {
            p.n = std::stoi(attr(node, "data-id"));
        } catch (...) {
            continue;
        }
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
        p.author = parse_5ch_name(raw_name, daily);
        if (xmlNode* t = first_descendant(node, [](xmlNode* n) { return tag_of(n) == "time"; })) {
            std::string dt = attr(t, "datetime");
            if (dt.empty()) dt = collapse(text_content(t));
            if (auto d = parse_date(dt, zone)) p.posted_at = d->iso;
            if (p.n == 1) c.published_raw = dt;
        }
        xmlNode* content = first_descendant(node, [](xmlNode* n) { return has_class(n, "post-content"); });
        p.text = content ? text_of(content) : "";
        p.links = post_links(content, url);
        p.replies_to = reply_refs(p.text, p.n);
        p.deleted = p.text == "あぼーん" || raw_name == "あぼーん";
        c.posts.push_back(std::move(p));
    }
    std::sort(c.posts.begin(), c.posts.end(), [](const ForumPost& a, const ForumPost& b) { return a.n < b.n; });
    c.posts.erase(std::unique(c.posts.begin(), c.posts.end(), [](const ForumPost& a, const ForumPost& b) { return a.n == b.n; }),
                  c.posts.end());
    if (!c.posts.empty() && c.posts.front().n == 1) c.published_at = c.posts.front().posted_at;
    if (!c.posts.empty() && c.posts.back().n >= 1000) c.closed = true;
    if (html.find("過去ログ倉庫に格納されています") != std::string::npos || html.find("このスレッドは過去ログ") != std::string::npos)
        c.closed = true;
    return c;
}

// ── PTT ──

Conversation read_ptt(const std::string& html, const std::string& url, const std::string& zone) {
    Conversation c;
    c.platform = "ptt";
    c.canonical_url = conversation_url("ptt", url);
    static const Regex key("/bbs/([A-Za-z0-9_-]+)/(M\\.\\d+\\.A\\.[0-9A-F]{3})\\.html");
    auto m = key.search(c.canonical_url);
    if (!m) throw ForumError("not a PTT article URL: " + url);
    c.board = m->group(1);
    c.thread_key = c.board + "/" + m->group(2);
    HtmlDoc doc(html);
    auto meta = [&](const std::string& tag) {
        return doc.read({"xpath://span[@class='article-meta-tag'][.='" + tag + "']/following-sibling::span[1]"});
    };
    std::string author = meta("作者"), title = meta("標題"), when = meta("時間");
    c.title = title.empty() ? doc.read({"title"}) : title;
    auto published = parse_date(when, zone);
    c.published_raw = when;
    if (published) c.published_at = published->iso;
    int year = published ? std::stoi(published->iso.substr(0, 4)) : 0;
    int month = published ? std::stoi(published->iso.substr(5, 2)) : 0;
    xmlNode* main = nullptr;
    for (const Hit& h : doc.select("#main-content"))
        if (h.node) { main = h.node; break; }
    // pushes first (read before they are removed from the article text)
    std::vector<xmlNode*> pushes;
    if (main) collect(main, [](xmlNode* n) { return tag_of(n) == "div" && has_class(n, "push"); }, pushes);
    ForumPost article;
    article.n = 0;
    article.key = "0";
    static const Regex who("\\A(\\S+)(?:\\s+\\((.*)\\))?\\z");
    if (auto w = who.search(author)) {
        article.author.user_id = w->group(1);
        article.author.nickname = w->group(2);
        article.author.name = author;
    }
    article.posted_at = c.published_at;
    std::map<std::string, int> occurrences;
    std::vector<ForumPost> push_posts;
    int n = 0;
    for (xmlNode* push : pushes) {
        auto span = [&](const char* cls) {
            xmlNode* s = first_descendant(push, [&](xmlNode* x) { return has_class(x, cls); });
            return s ? text_content(s) : std::string();
        };
        ForumPost p;
        p.n = ++n;
        p.push_tag = py_strip(span("push-tag"));
        p.author.user_id = py_strip(span("push-userid"));
        p.author.name = p.author.user_id;
        std::string content = py_strip(span("push-content"));
        if (starts_with(content, ":")) content = py_strip(content.substr(1));
        p.text = content;
        std::string ipdt = ip_re().sub("", span("push-ipdatetime"));  // the pusher's IP is never kept
        static const Regex md("(\\d{1,2})/(\\d{1,2})(?:\\s+(\\d{1,2}):(\\d{2}))?");
        std::string stamp;
        if (auto t = md.search(ipdt)) {
            int pm = std::stoi(t->group(1)), pd = std::stoi(t->group(2));
            int py = year ? (pm < month ? year + 1 : year) : 0;
            stamp = t->group(0);
            if (py) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%04d/%02d/%02d %s:%s", py, pm, pd,
                              t->group(3).empty() ? "00" : t->group(3).c_str(), t->group(4).empty() ? "00" : t->group(4).c_str());
                if (auto d = parse_date(buf, zone)) p.posted_at = d->iso;
            }
        }
        std::string basis = p.author.user_id + "\n" + stamp + "\n" + p.push_tag + "\n" + collapse(p.text);
        std::string digest = sha256_hex(basis).substr(0, 16);
        int k = occurrences[digest]++;
        p.key = "c" + digest + (k ? "-" + std::to_string(k) : "");
        p.replies_to = {0};
        push_posts.push_back(std::move(p));
    }
    // the article: #main-content without the metalines and the pushes; IPs replaced
    if (main) {
        for (xmlNode* push : pushes) {
            xmlUnlinkNode(push);
            xmlFreeNode(push);
        }
        doc.drop("div.article-metaline");
        doc.drop("div.article-metaline-right");
        article.text = ip_re().sub("[ip]", text_of(main));
        article.links = post_links(main, url);
    }
    static const Regex re_title("\\A[Rr][Ee]\\s*:\\s*(.+)\\z");
    if (auto r = re_title.search(c.title)) c.answers_title = py_strip(r->group(1));
    static const Regex quote("※\\s*引述《\\s*([^》\\s]+)[^》]*》之銘言");
    if (auto q = quote.search(article.text)) c.quoted_author = q->group(1);
    c.posts.push_back(std::move(article));
    for (auto& p : push_posts) c.posts.push_back(std::move(p));
    return c;
}

}  // namespace

std::string ForumPost::digest() const {
    std::string basis = std::to_string(n) + "\n" + author.name + "\n" + author.daily_id + "\n" + author.trip + "\n" +
                        posted_at + "\n" + push_tag + "\n" + collapse(text) + (deleted ? "\n[deleted]" : "");
    return sha256_hex(basis);
}

json::Value ForumPost::to_json(const std::string& platform, const std::string& thread_key) const {
    json::Value p = json::Value::object();
    p.set("n", n);
    p.set("post_id", thread_key + "#" + key);
    json::Value a = json::Value::object();
    if (!author.name.empty()) a.set("name", author.name);
    if (author.anonymous) a.set("anonymous", true);
    if (!author.user_id.empty() && platform == "ptt") a.set("user_id", author.user_id);
    if (!author.nickname.empty()) a.set("nickname", author.nickname);
    if (!author.trip.empty()) a.set("trip", author.trip);
    if (!author.daily_id.empty()) a.set("daily_id", author.daily_id);
    if (author.cap) a.set("cap", true);
    p.set("author", a);
    if (!posted_at.empty()) p.set("posted_at", posted_at);
    p.set("text", text);
    json::Value r = json::Value::array();
    for (int x : replies_to) r.push(x);
    p.set("replies_to", r);
    if (!links.empty()) {
        json::Value l = json::Value::array();
        for (const auto& x : links) l.push(x);
        p.set("links", l);
    }
    if (!push_tag.empty()) p.set("push", push_tag);
    if (deleted) p.set("deleted", true);
    return p;
}

std::vector<int> reply_refs(const std::string& text, int own_n) {
    static const Regex ref("(?:>>|＞＞|≫)\\s*(\\d{1,4}(?:\\s*-\\s*\\d{1,4})?(?:\\s*,\\s*\\d{1,4}(?:\\s*-\\s*\\d{1,4})?)*)");
    std::vector<int> out;
    std::set<int> seen;
    for (const auto& m : ref.finditer(nfkc_lite(text))) {
        for (std::string part : split(m.group(1), ',')) {
            part = replace_all(py_strip(part), " ", "");
            int a, b;
            size_t dash = part.find('-');
            try {
                if (dash == std::string::npos) a = b = std::stoi(part);
                else { a = std::stoi(part.substr(0, dash)); b = std::stoi(part.substr(dash + 1)); }
            } catch (...) {
                continue;
            }
            if (b < a) std::swap(a, b);
            if (b - a > 20) b = a + 20;  // a range is bounded: ">>1-1000" names no conversation partner
            for (int x = a; x <= b; ++x) {
                if (x >= 1 && (own_n <= 0 || x < own_n) && seen.insert(x).second) out.push_back(x);
                if (out.size() >= 32) return out;
            }
        }
    }
    return out;
}

ForumAuthor parse_5ch_name(const std::string& raw_name, const std::string& daily_id) {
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

void mark_anonymous(std::vector<ForumPost>& posts) {
    std::map<std::string, int> counts;
    int named = 0;
    for (const auto& p : posts)
        if (p.author.trip.empty() && !p.author.cap && !p.author.name.empty()) { counts[p.author.name]++; named++; }
    std::string dominant;
    int best = 0;
    for (const auto& [k, v] : counts)
        if (v > best) { best = v; dominant = k; }
    bool dominant_is_default = named >= 5 && best * 10 >= named * 3;  // the board's default name
    for (auto& p : posts) {
        if (p.author.name.find("名無し") != std::string::npos) p.author.anonymous = true;
        if (dominant_is_default && p.author.name == dominant && p.author.trip.empty() && !p.author.cap)
            p.author.anonymous = true;
    }
}

std::string conversation_url(const std::string& dialect, const std::string& url) {
    if (dialect == "5ch") {
        static const Regex re("\\A(https?://[^/]+/test/read\\.cgi/[a-z0-9]+/\\d{9,10})/");
        if (auto m = re.search(url)) return canonical_url(m->group(1) + "/");
        return canonical_url(url);
    }
    return canonical_url(url_defrag(url));
}

std::string incremental_url(const std::string& dialect, const std::string& canonical, int from) {
    if (dialect != "5ch" || from <= 1) return canonical;
    return canonical + std::to_string(from) + "-n";
}

Conversation read_conversation(const std::string& dialect, const std::string& html, const std::string& url,
                               const std::string& timezone) {
    if (dialect == "5ch") return read_5ch(html, url, timezone);
    if (dialect == "ptt") return read_ptt(html, url, timezone);
    throw ForumError("unknown conversation dialect " + dialect);
}

std::string transcript(const Conversation& c) {
    std::string out;
    for (const auto& p : c.posts) {
        if (!out.empty()) out += "\n\n";
        std::string head;
        if (c.platform == "ptt") {
            head = p.n == 0 ? (p.author.name.empty() ? "" : p.author.name) : p.push_tag + " " + p.author.user_id;
            head = "#" + std::to_string(p.n) + " " + head;
        } else {
            head = ">>" + std::to_string(p.n) + " " + p.author.name;
            if (!p.author.trip.empty()) head += " " + p.author.trip;
            if (!p.author.daily_id.empty()) head += " ID:" + p.author.daily_id;
        }
        if (!p.posted_at.empty()) head += " " + p.posted_at;
        out += py_strip(head) + "\n" + (p.deleted ? std::string("[deleted]") : p.text);
    }
    return out;
}

}  // namespace ghn
