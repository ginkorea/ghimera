#include "forum.hpp"
#include "forum_markup.hpp"

#include <algorithm>
#include <arpa/inet.h>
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

std::vector<RxMatch> address_matches(const std::string& text) {
    if (text.find_first_of(".:") == std::string::npos) return {};
    static const Regex candidate(
        R"((?<![0-9A-Za-z_.])(?:(?:[0-9A-Fa-f]{1,4}:|::)[0-9A-Fa-f:.]+|(?:[0-9]{1,3}\.){3}[0-9]{1,3})(?![0-9A-Za-z_.]))");
    auto matches = candidate.finditer(text);
    std::erase_if(matches, [](const auto& match) {
        in_addr ipv4{};
        in6_addr ipv6{};
        const auto address = match.group(0);
        return inet_pton(AF_INET, address.c_str(), &ipv4) != 1 && inet_pton(AF_INET6, address.c_str(), &ipv6) != 1;
    });
    return matches;
}

std::string redact_addresses(std::string text, const std::vector<RxMatch>& matches, const char* replacement) {
    for (auto match = matches.rbegin(); match != matches.rend(); ++match)
        text.replace(match->start, match->end - match->start, replacement);
    return text;
}

bool contains_link_address(const std::string& url) {
    std::string decoded = url;
    for (int depth = 0; depth < 2 && decoded.find('%') != std::string::npos; ++depth)
        decoded = percent_decoded(decoded);
    return !address_matches(url).empty() || !address_matches(decoded).empty();
}

std::vector<std::string> redacted_links(xmlNode* content, const std::string& base, const std::string& source,
                                        const std::string& text) {
    auto candidates = post_links(content, base);
    for (auto& url : plain_http_links(text))
        candidates.push_back(std::move(url));
    std::vector<std::string> links;
    std::set<std::string> seen;
    for (const auto& url : candidates) {
        if (links.size() == 50) break;
        if (url_defrag(url) != source && !public_http_host(url).empty() && !contains_link_address(url) &&
            seen.insert(url).second)
            links.push_back(url);
    }
    return links;
}

class BbsArticle final : public ForumAdapter {
public:
    std::string thread_url(const std::string& url) const override { return canonical_url(url_defrag(url)); }
    Conversation read(const std::string& html, const std::string& url, const std::string& zone, bool retain_origin,
                      const MediaRecipe* media) const override;
};

Conversation BbsArticle::read(const std::string& html, const std::string& url, const std::string& zone,
                              bool retain_origin, const MediaRecipe* media) const {
    Conversation c;
    c.layout = ForumLayout::bbs_article;
    c.canonical_url = thread_url(url);
    static const Regex key("/bbs/([A-Za-z0-9_-]+)/(M\\.\\d+\\.A\\.[0-9A-F]{3})\\.html");
    auto m = key.search(c.canonical_url);
    if (!m) throw ForumError("invalid BBS article URL: " + url);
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
        if (h.node) {
            main = h.node;
            break;
        }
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
        const std::string metadata = py_strip(span("push-ipdatetime"));
        const auto matches = address_matches(metadata);
        const std::string ipdt = redact_addresses(metadata, matches, "");
        static const Regex md("(\\d{1,2})/(\\d{1,2})(?:\\s+(\\d{1,2}):(\\d{2}))?");
        std::string stamp;
        if (auto t = md.search(ipdt)) {
            int pm = std::stoi(t->group(1)), pd = std::stoi(t->group(2));
            int py = year ? (pm < month ? year + 1 : year) : 0;
            stamp = t->group(0);
            if (py) {
                char buf[32];
                std::snprintf(buf, sizeof buf, "%04d/%02d/%02d %s:%s", py, pm, pd,
                              t->group(3).empty() ? "00" : t->group(3).c_str(),
                              t->group(4).empty() ? "00" : t->group(4).c_str());
                if (auto d = parse_date(buf, zone)) p.posted_at = d->iso;
            }
        }
        if (retain_origin && !stamp.empty() && !matches.empty()) p.origin_metadata.push_back(metadata);
        std::string basis = p.author.user_id + "\n" + stamp + "\n" + p.push_tag + "\n" + collapse(content);
        std::string digest = sha256_hex(basis).substr(0, 16);
        int k = occurrences[digest]++;
        p.key = "c" + digest + (k ? "-" + std::to_string(k) : "");
        const auto mentioned_addresses = address_matches(content);
        auto* authored = first_descendant(push, [](xmlNode* node) { return has_class(node, "push-content"); });
        p.links = redacted_links(authored, url, c.canonical_url, content);
        p.text = redact_addresses(std::move(content), mentioned_addresses, "[ip]");
        p.replies_to = {0};
        if (media && media->capture && authored)
            p.media = find_media(doc, url, *media, post_links(authored, url), authored);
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
        const std::string body = text_of(main);
        if (retain_origin) {
            static const Regex footer(R"(^\s*※\s*(?:發信站|发信站|編輯|编辑))");
            for (const auto& line : py_splitlines(body))
                if (footer.search(line) && !address_matches(line).empty()) article.origin_metadata.push_back(line);
        }
        article.text = redact_addresses(body, address_matches(body), "[ip]");
        article.links = redacted_links(main, url, c.canonical_url, body);
        if (media && media->capture) article.media = find_media(doc, url, *media, post_links(main, url), main);
    }
    static const Regex re_title("\\A[Rr][Ee]\\s*:\\s*(.+)\\z");
    if (auto r = re_title.search(c.title)) c.answers_title = py_strip(r->group(1));
    static const Regex quote("※\\s*引述《\\s*([^》\\s]+)[^》]*》之銘言");
    if (auto q = quote.search(article.text)) c.quoted_author = q->group(1);
    c.posts.push_back(std::move(article));
    for (auto& p : push_posts)
        c.posts.push_back(std::move(p));
    return c;
}

}  // namespace

const ForumAdapter& bbs_article() {
    static const BbsArticle adapter;
    return adapter;
}

}  // namespace ghn
