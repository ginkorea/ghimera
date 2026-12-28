#include "forum_markup.hpp"

#include <set>

#include "compat/boards.hpp"
#include "html.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::forum_markup {

namespace {
std::string unwrap_jump(const std::string& link) {
    static const Regex jump(compat::boards::redirect_pattern);
    if (auto m = jump.search(link)) return m->group(1);
    return link;
}
}  // namespace

std::vector<std::string> post_links(xmlNode* content, const std::string& base, const Quote& quote) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    std::function<void(xmlNode*)> walk = [&](xmlNode* n) {
        if (n->type == XML_ELEMENT_NODE && tag_of(n) == "a") {
            std::string href = py_strip(attr(n, "href"));
            std::string text = collapse(text_content(n));
            const bool reply_anchor =
                starts_with(text, ">>") || starts_with(text, "＞＞") || (quote && starts_with(text, "≫"));
            const bool linked_quote = reply_anchor && quote && !href.empty() && quote(n, href, text);
            if (!href.empty() && (!reply_anchor || linked_quote) && !starts_with(href, "#") &&
                !starts_with(href, "javascript:") && !starts_with(href, "mailto:") &&
                href.find("/cdn-cgi/l/email-protection") == std::string::npos) {
                std::string u = unwrap_jump(url_join(base, href));
                if (out.size() < 50 && is_authored_http_url(u) && seen.insert(u).second) out.push_back(std::move(u));
            }
        }
        for (xmlNode* c = n->children; c; c = c->next)
            walk(c);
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
        if (pred(c))
            out.push_back(c);
        else
            collect(c, pred, out);
    }
}

}  // namespace ghn::forum_markup
