#include "html.hpp"

#include <cctype>
#include <functional>
#include <iconv.h>
#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

#include <cerrno>
#include <cstring>
#include <mutex>
#include <set>
#include <stdexcept>

#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {

namespace {

void quiet_errors(void*, const char*, ...) {}

void init_libxml() {
    static std::once_flag once;
    std::call_once(once, [] {
        xmlInitParser();
        xmlSetGenericErrorFunc(nullptr, quiet_errors);
    });
}

const std::set<std::string>& dropped_tags() {
    static const std::set<std::string> s = {"script", "style", "noscript", "template", "iframe",
                                            "svg", "form", "button", "nav", "footer"};
    return s;
}

const std::set<std::string>& block_tags() {
    static const std::set<std::string> s = {
        "address", "article", "aside", "blockquote", "br", "caption", "dd", "div", "dl", "dt", "figcaption",
        "figure", "h1", "h2", "h3", "h4", "h5", "h6", "header", "hr", "li", "main", "ol", "p", "pre",
        "section", "table", "td", "th", "tr", "ul"};
    return s;
}

// ── CSS → XPath (cssselect's GenericTranslator semantics for the supported forms) ──

std::string xpath_literal(const std::string& s) {
    if (s.find('\'') == std::string::npos) return "'" + s + "'";
    if (s.find('"') == std::string::npos) return "\"" + s + "\"";
    std::string out = "concat(";
    std::vector<std::string> parts = split(s, '\'');
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += ",\"'\",";
        out += "'" + parts[i] + "'";
    }
    return out + ")";
}

struct CssParser {
    std::string s;
    size_t i = 0;

    [[noreturn]] void fail(const std::string& why) const { throw std::invalid_argument("css does not compile: " + why); }
    bool eof() const { return i >= s.size(); }
    void ws() { while (!eof() && std::isspace(static_cast<unsigned char>(s[i]))) ++i; }
    static bool ident_char(char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80;
    }
    std::string ident() {
        std::string out;
        while (!eof()) {
            if (s[i] == '\\' && i + 1 < s.size()) { out += s[i + 1]; i += 2; continue; }
            if (!ident_char(s[i])) break;
            out += s[i++];
        }
        if (out.empty()) fail("expected a name at " + std::to_string(i));
        return out;
    }
    std::string value() {
        ws();
        if (!eof() && (s[i] == '"' || s[i] == '\'')) {
            char q = s[i++];
            std::string out;
            while (!eof() && s[i] != q) {
                if (s[i] == '\\' && i + 1 < s.size()) { out += s[i + 1]; i += 2; continue; }
                out += s[i++];
            }
            if (eof()) fail("unterminated string");
            ++i;
            return out;
        }
        return ident();
    }
    // One compound selector: element name and predicates.
    std::pair<std::string, std::vector<std::string>> compound() {
        std::string element = "*";
        std::vector<std::string> preds;
        if (!eof() && s[i] == '*') { ++i; }
        else if (!eof() && ident_char(s[i])) { element = ident(); }
        while (!eof()) {
            char c = s[i];
            if (c == '#') {
                ++i;
                preds.push_back("@id = " + xpath_literal(ident()));
            } else if (c == '.') {
                ++i;
                preds.push_back("@class and contains(concat(' ', normalize-space(@class), ' '), " +
                                xpath_literal(" " + ident() + " ") + ")");
            } else if (c == '[') {
                ++i;
                ws();
                std::string name = ident();
                ws();
                if (eof()) fail("unterminated attribute selector");
                if (s[i] == ']') { ++i; preds.push_back("@" + name); continue; }
                std::string op;
                if (s[i] == '=') { op = "="; ++i; }
                else if (i + 1 < s.size() && s[i + 1] == '=') { op = s.substr(i, 2); i += 2; }
                else fail("bad attribute operator");
                std::string v = value();
                ws();
                if (eof() || s[i] != ']') fail("expected ']'");
                ++i;
                std::string a = "@" + name, lit = xpath_literal(v);
                if (op == "=") preds.push_back(a + " = " + lit);
                else if (op == "~=")
                    preds.push_back(a + " and contains(concat(' ', normalize-space(" + a + "), ' '), " + xpath_literal(" " + v + " ") + ")");
                else if (op == "^=") preds.push_back(a + " and starts-with(" + a + ", " + lit + ")");
                else if (op == "$=")
                    preds.push_back(a + " and substring(" + a + ", string-length(" + a + ")-" + std::to_string(v.size() - 1) + ") = " + lit);
                else if (op == "*=") preds.push_back(a + " and contains(" + a + ", " + lit + ")");
                else if (op == "|=") preds.push_back(a + " and (" + a + " = " + lit + " or starts-with(" + a + ", " + xpath_literal(v + "-") + "))");
                else fail("unsupported attribute operator " + op);
            } else if (c == ':') {
                ++i;
                std::string name = ascii_lower(ident());
                if (name == "first-child") preds.push_back("count(preceding-sibling::*) = 0");
                else if (name == "last-child") preds.push_back("count(following-sibling::*) = 0");
                else if (name == "only-child") preds.push_back("count(preceding-sibling::*) = 0 and count(following-sibling::*) = 0");
                else if (name == "nth-child" || name == "nth-of-type") {
                    if (eof() || s[i] != '(') fail("nth-child needs (n)");
                    ++i;
                    std::string arg;
                    while (!eof() && s[i] != ')') arg += s[i++];
                    if (eof()) fail("unterminated nth-child");
                    ++i;
                    arg = py_strip(arg);
                    for (char d : arg)
                        if (!std::isdigit(static_cast<unsigned char>(d))) fail("nth-child supports a number only");
                    int n = std::stoi(arg);
                    if (name == "nth-child") preds.push_back("count(preceding-sibling::*) = " + std::to_string(n - 1));
                    else preds.push_back("count(preceding-sibling::" + element + ") = " + std::to_string(n - 1));
                } else if (name == "not") {
                    if (eof() || s[i] != '(') fail(":not needs (selector)");
                    ++i;
                    ws();
                    auto inner = compound();
                    ws();
                    if (eof() || s[i] != ')') fail("unterminated :not");
                    ++i;
                    std::string cond = inner.first == "*" ? "" : "name() = " + xpath_literal(inner.first);
                    for (const auto& p : inner.second) cond += (cond.empty() ? "" : " and ") + std::string("(") + p + ")";
                    preds.push_back("not(" + (cond.empty() ? std::string("1") : cond) + ")");
                } else {
                    fail("unsupported pseudo-class :" + name);
                }
            } else {
                break;
            }
        }
        return {element, preds};
    }
    static std::string render(const std::pair<std::string, std::vector<std::string>>& c) {
        std::string out = c.first;
        if (c.second.size() == 1) out += "[" + c.second[0] + "]";
        else if (c.second.size() > 1) {
            out += "[";
            for (size_t k = 0; k < c.second.size(); ++k) out += (k ? " and (" : "(") + c.second[k] + ")";
            out += "]";
        }
        return out;
    }
    std::string selector() {
        ws();
        std::string path = "descendant-or-self::" + render(compound());
        while (true) {
            size_t before = i;
            ws();
            if (eof() || s[i] == ',') break;
            char comb = ' ';
            if (s[i] == '>' || s[i] == '+' || s[i] == '~') { comb = s[i++]; ws(); }
            else if (before == i) fail("unexpected '" + std::string(1, s[i]) + "'");
            auto c = compound();
            if (comb == ' ') path += "/descendant-or-self::*/" + render(c);
            else if (comb == '>') path += "/" + render(c);
            else if (comb == '~') path += "/following-sibling::" + render(c);
            else {
                std::string cond = c.first == "*" ? "" : "(name() = " + xpath_literal(c.first) + ") and ";
                std::string r = "*[" + cond + "(position() = 1)";
                for (const auto& p : c.second) r += " and (" + p + ")";
                path += "/following-sibling::" + r + "]";
            }
        }
        return path;
    }
    std::string group() {
        std::vector<std::string> parts;
        while (true) {
            parts.push_back(selector());
            ws();
            if (eof()) break;
            if (s[i] != ',') fail("unexpected '" + std::string(1, s[i]) + "'");
            ++i;
        }
        return join(parts, " | ");
    }
};

std::string node_string(xmlNode* n) {
    xmlChar* c = xmlNodeGetContent(n);
    std::string out = c ? reinterpret_cast<char*>(c) : "";
    if (c) xmlFree(c);
    return out;
}

std::string iconv_decode(const std::string& body, const std::string& from) {
    iconv_t cd = iconv_open("UTF-8", from.c_str());
    if (cd == reinterpret_cast<iconv_t>(-1)) throw std::invalid_argument("unknown charset");
    std::string out;
    out.reserve(body.size() * 2);
    char* in = const_cast<char*>(body.data());
    size_t in_left = body.size();
    char buf[16384];
    while (in_left > 0) {
        char* o = buf;
        size_t o_left = sizeof buf;
        size_t rc = iconv(cd, &in, &in_left, &o, &o_left);
        out.append(buf, sizeof buf - o_left);
        if (rc == static_cast<size_t>(-1)) {
            if (errno == E2BIG) continue;
            // EILSEQ / EINVAL: one undecodable byte becomes U+FFFD (errors="replace").
            out += "\xEF\xBF\xBD";
            ++in;
            --in_left;
            iconv(cd, nullptr, nullptr, nullptr, nullptr);
        }
    }
    iconv_close(cd);
    return out;
}

std::string iconv_name(std::string name) {
    name = ascii_lower(name);
    if (name == "gb2312" || name == "gbk" || name == "gb_2312-80" || name == "x-gbk") return "GB18030";
    if (name == "big5" || name == "big-5") return "BIG5-HKSCS";
    if (name == "shift_jis" || name == "shift-jis" || name == "sjis" || name == "x-sjis" || name == "ms_kanji" ||
        name == "windows-31j" || name == "cp932")
        return "CP932";
    if (name == "euc-jp" || name == "eucjp") return "EUC-JP";
    if (name == "utf8") return "UTF-8";
    return name;
}

}  // namespace

std::string css_to_xpath(const std::string& css) {
    CssParser p{css};
    return p.group();
}

std::string check_selector(const std::string& selector) {
    init_libxml();
    std::string xpath;
    try {
        xpath = starts_with(selector, "xpath:") ? selector.substr(6) : css_to_xpath(selector);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    xmlXPathCompExprPtr comp = xmlXPathCompile(reinterpret_cast<const xmlChar*>(xpath.c_str()));
    if (!comp) return starts_with(selector, "xpath:") ? "xpath does not compile" : "css translates to an invalid xpath";
    xmlXPathFreeCompExpr(comp);
    return "";
}

std::string decode_body(const std::string& body, const std::string& header, std::string* charset_out) {
    std::string charset;
    std::vector<std::string> parts = split(header, ';');
    for (size_t k = 1; k < parts.size(); ++k) {
        std::string p = py_strip(parts[k]);
        if (starts_with(ascii_lower(p), "charset=")) {
            charset = py_strip(p.substr(8));
            while (!charset.empty() && (charset.front() == '"' || charset.front() == '\'')) charset.erase(0, 1);
            while (!charset.empty() && (charset.back() == '"' || charset.back() == '\'')) charset.pop_back();
        }
    }
    if (charset.empty()) {
        static const Regex meta("(?i)<meta[^>]+charset\\s*=\\s*[\"']?([A-Za-z0-9_.:-]+)");
        std::string head = body.substr(0, 4096);
        // the head may hold invalid UTF-8; PCRE2_MATCH_INVALID_UTF keeps the match defined
        if (auto m = meta.search(head)) charset = m->group(1);
    }
    std::string name = charset.empty() ? "UTF-8" : iconv_name(charset);
    if (charset_out) *charset_out = charset.empty() ? "utf-8" : charset;
    if (name == "UTF-8" || name == "utf-8") return utf8_sanitize(body);
    try {
        std::string text = iconv_decode(body, name);
        std::string declared = ascii_lower(charset);
        if (name == "CP932" && declared != "cp932" && declared != "windows-31j") {
            // Shift_JIS read as CP932 keeps the NEC and IBM characters Python's strict shift_jis
            // turns into U+FFFD; the six JIS X 0208 code points the two tables map differently are
            // put back to the JIS (Python) form, so text and digests agree with the Python core.
            static const std::pair<const char*, const char*> jis[] = {
                {"\uFF5E", "\u301C"}, {"\u2225", "\u2016"}, {"\uFF0D", "\u2212"},
                {"\uFFE0", "\u00A2"}, {"\uFFE1", "\u00A3"}, {"\uFFE2", "\u00AC"}};
            for (const auto& [ms, j] : jis) text = replace_all(text, ms, j);
        }
        return text;
    } catch (const std::invalid_argument&) {
        return utf8_sanitize(body);
    }
}

HtmlDoc::HtmlDoc(const std::string& utf8_text) {
    init_libxml();
    std::string cleaned = utf8_text;
    static const Regex decl("\\A\\s*<\\?xml[^>]*\\?>");
    if (auto m = decl.search(cleaned)) cleaned.erase(m->start, m->end - m->start);
    if (py_strip(cleaned).empty()) cleaned = "<html></html>";
    doc_ = htmlReadMemory(cleaned.data(), static_cast<int>(cleaned.size()), nullptr, "UTF-8",
                          HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING | HTML_PARSE_NONET |
                              HTML_PARSE_COMPACT);
    if (!doc_) throw std::runtime_error("html does not parse");
}

HtmlDoc::~HtmlDoc() {
    if (doc_) xmlFreeDoc(doc_);
}

xmlNode* HtmlDoc::root() const { return xmlDocGetRootElement(doc_); }

xmlNode* HtmlDoc::body() const {
    xmlNode* r = root();
    if (!r) return nullptr;
    for (xmlNode* c = r->children; c; c = c->next)
        if (c->type == XML_ELEMENT_NODE && tag_of(c) == "body") return c;
    return nullptr;
}

std::vector<Hit> HtmlDoc::select(const std::string& selector, xmlNode* context) const {
    std::string xpath = starts_with(selector, "xpath:") ? selector.substr(6) : css_to_xpath(selector);
    std::vector<Hit> out;
    xmlXPathContextPtr ctx = xmlXPathNewContext(doc_);
    if (!ctx) return out;
    ctx->node = context ? context : root();
    xmlXPathObjectPtr obj = xmlXPathEvalExpression(reinterpret_cast<const xmlChar*>(xpath.c_str()), ctx);
    if (obj) {
        if (obj->type == XPATH_NODESET && obj->nodesetval) {
            for (int k = 0; k < obj->nodesetval->nodeNr; ++k) {
                xmlNode* n = obj->nodesetval->nodeTab[k];
                Hit h;
                if (n->type == XML_ELEMENT_NODE) h.node = n;
                else h.text = node_string(n);
                out.push_back(std::move(h));
            }
        } else if (obj->type == XPATH_STRING) {
            out.push_back(Hit{nullptr, obj->stringval ? reinterpret_cast<char*>(obj->stringval) : ""});
        } else if (obj->type == XPATH_NUMBER || obj->type == XPATH_BOOLEAN) {
            xmlChar* s = xmlXPathCastToString(obj);
            out.push_back(Hit{nullptr, s ? reinterpret_cast<char*>(s) : ""});
            if (s) xmlFree(s);
        }
        xmlXPathFreeObject(obj);
    }
    xmlXPathFreeContext(ctx);
    return out;
}

std::string HtmlDoc::read(const std::vector<std::string>& selectors, const std::vector<std::string>& attributes) const {
    for (const auto& selector : selectors) {
        std::vector<std::string> values;
        for (const Hit& h : select(selector)) {
            if (!h.node) { values.push_back(collapse(h.text)); continue; }
            std::string found;
            for (const auto& name : attributes) {
                std::string v = attr(h.node, name.c_str());
                if (!v.empty()) { found = v; break; }
            }
            values.push_back(!found.empty() ? collapse(found) : text_of(h.node));
        }
        std::vector<std::string> kept;
        for (auto& v : values)
            if (!v.empty()) kept.push_back(v);
        std::string text = py_strip(join(kept, "\n"));
        if (!text.empty()) return text;
    }
    return "";
}

void HtmlDoc::drop(const std::string& selector) {
    // Unlink every hit first, then free: a hit nested in another hit is detached from it before
    // either is freed, so nothing is freed twice (lxml's drop_tree keeps proxies alive instead).
    std::vector<xmlNode*> dropped;
    for (const Hit& h : select(selector)) {
        if (h.node && h.node->parent && h.node->parent->type != XML_DOCUMENT_NODE &&
            h.node->parent->type != XML_HTML_DOCUMENT_NODE) {
            xmlUnlinkNode(h.node);
            dropped.push_back(h.node);
        }
    }
    for (xmlNode* n : dropped) xmlFreeNode(n);
}

std::vector<xmlNode*> HtmlDoc::iter(const std::vector<std::string>& tags, xmlNode* scope) const {
    std::vector<xmlNode*> out;
    xmlNode* start = scope ? scope : root();
    if (!start) return out;
    std::vector<xmlNode*> stack{start};
    // document order: pre-order traversal
    std::function<void(xmlNode*)> walk = [&](xmlNode* n) {
        if (n->type == XML_ELEMENT_NODE) {
            std::string t = tag_of(n);
            for (const auto& want : tags)
                if (want == t) { out.push_back(n); break; }
        }
        for (xmlNode* c = n->children; c; c = c->next) walk(c);
    };
    walk(start);
    return out;
}

std::string tag_of(xmlNode* node) {
    return node && node->name ? ascii_lower(reinterpret_cast<const char*>(node->name)) : "";
}

std::string attr(xmlNode* node, const char* name) {
    if (!node) return "";
    xmlChar* v = xmlGetProp(node, reinterpret_cast<const xmlChar*>(name));
    std::string out = v ? reinterpret_cast<char*>(v) : "";
    if (v) xmlFree(v);
    return out;
}

std::string text_content(xmlNode* node) { return node ? node_string(node) : ""; }

std::string text_of(xmlNode* element) {
    std::string pieces;
    std::function<void(xmlNode*)> walk = [&](xmlNode* node) {
        if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
            if (node->content) pieces += reinterpret_cast<const char*>(node->content);
            return;
        }
        if (node->type != XML_ELEMENT_NODE) return;  // comments and PIs: their text is skipped
        std::string tag = tag_of(node);
        if (dropped_tags().count(tag)) return;
        bool block = block_tags().count(tag) > 0;
        if (block) pieces += "\n";
        for (xmlNode* c = node->children; c; c = c->next) walk(c);
        if (block) pieces += "\n";
    };
    walk(element);
    std::vector<std::string> lines;
    for (const auto& line : py_splitlines(pieces)) {
        std::string c = collapse(line);
        if (!c.empty()) lines.push_back(c);
    }
    return join(lines, "\n");
}

std::vector<std::pair<std::string, std::string>> anchors(const HtmlDoc& doc, const std::string& base_url) {
    std::vector<std::pair<std::string, std::string>> found;
    std::set<std::string> seen;
    std::string base = base_url;
    for (xmlNode* b : doc.iter({"base"})) {
        std::string href = attr(b, "href");
        if (!href.empty()) {
            base = url_join(base_url, py_strip(href));
            break;
        }
    }
    for (xmlNode* a : doc.iter({"a"})) {
        std::string href = py_strip(attr(a, "href"));
        if (href.empty() || starts_with(href, "javascript:") || starts_with(href, "mailto:") ||
            starts_with(href, "tel:") || starts_with(href, "#"))
            continue;
        std::string u = url_defrag(url_join(base, href));
        if (!seen.insert(u).second) continue;
        found.emplace_back(u, collapse(text_content(a)));
    }
    return found;
}

std::vector<std::tuple<std::string, std::string, std::string>> feed_entries(const std::string& body) {
    init_libxml();
    std::string head = ascii_lower(body.substr(0, 4096));
    if (head.find("<!doctype") != std::string::npos || head.find("<!entity") != std::string::npos)
        throw std::invalid_argument("feed declares a DTD or entity; refused");
    xmlDoc* doc = xmlReadMemory(body.data(), static_cast<int>(body.size()), nullptr, nullptr,
                                XML_PARSE_NONET | XML_PARSE_NOCDATA | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if (!doc) throw std::invalid_argument("feed is not well-formed XML");
    auto local = [](xmlNode* n) { return ascii_lower(reinterpret_cast<const char*>(n->name)); };
    auto lead_text = [](xmlNode* n) {
        std::string t;
        for (xmlNode* c = n->children; c && c->type != XML_ELEMENT_NODE; c = c->next)
            if ((c->type == XML_TEXT_NODE || c->type == XML_CDATA_SECTION_NODE) && c->content)
                t += reinterpret_cast<const char*>(c->content);
        return t;
    };
    auto child_text = [&](xmlNode* n, std::initializer_list<const char*> names) -> std::string {
        for (xmlNode* c = n->children; c; c = c->next) {
            if (c->type != XML_ELEMENT_NODE) continue;
            std::string ln = local(c);
            for (const char* want : names)
                if (ln == want) {
                    std::string t = py_strip(lead_text(c));
                    if (!t.empty()) return t;
                }
        }
        return "";
    };
    std::vector<std::tuple<std::string, std::string, std::string>> entries;
    std::function<void(xmlNode*)> walk = [&](xmlNode* n) {
        if (n->type == XML_ELEMENT_NODE) {
            std::string name = local(n);
            if (name == "item") {
                std::string link = child_text(n, {"link"});
                if (link.empty()) link = child_text(n, {"guid"});
                if (!link.empty())
                    entries.emplace_back(link, child_text(n, {"title"}), child_text(n, {"pubdate", "date", "published", "updated"}));
            } else if (name == "entry") {
                std::string href;
                for (xmlNode* c = n->children; c; c = c->next) {
                    if (c->type == XML_ELEMENT_NODE && local(c) == "link") {
                        std::string rel = attr(c, "rel");
                        if (rel.empty() || rel == "alternate") { href = attr(c, "href"); break; }
                    }
                }
                if (!href.empty()) entries.emplace_back(href, child_text(n, {"title"}), child_text(n, {"published", "updated"}));
            } else if (name == "url" || name == "sitemap") {
                std::string loc = child_text(n, {"loc"});
                if (!loc.empty()) entries.emplace_back(loc, "", child_text(n, {"lastmod"}));
            }
        }
        for (xmlNode* c = n->children; c; c = c->next) walk(c);
    };
    walk(xmlDocGetRootElement(doc));
    xmlFreeDoc(doc);
    return entries;
}

std::string html_barrier(const std::string& content_type, const std::string& content) {
    if (content_type != "text/html" && content_type != "application/xhtml+xml") return "";
    std::string body = ascii_lower(utf8_sanitize(content.substr(0, 200000)));
    if (body.find("type=") != std::string::npos && body.find("password") != std::string::npos &&
        body.find("sign in to continue") != std::string::npos)
        return "login_wall";
    if (body.find("subscribe to continue reading") != std::string::npos ||
        body.find("data-paywall=\"true\"") != std::string::npos)
        return "paywall";
    if (body.find("<title>security check - substation</title>") != std::string::npos &&
        body.find("document.cookie") != std::string::npos && body.find("__substation_pow") != std::string::npos)
        return "challenge_not_solved";
    for (const char* marker : {"cf-turnstile", "g-recaptcha", "h-captcha", "captcha-container", "<title>just a moment",
                               "<title>access denied", "verify you are human"})
        if (body.find(marker) != std::string::npos) return "challenge_not_solved";
    return "";
}

Extracted extract_item(const std::string& body, const std::string& content_type_header, const std::string& url,
                       const std::string& link_text, const std::string& date_hint, const Extraction& x) {
    const std::string& zone = x.timezone;
    std::string content_type = ascii_lower(py_strip(split(content_type_header, ';')[0]));
    Extracted e;
    if (content_type == "application/pdf" || starts_with(body, "%PDF-")) {
        // A PDF's text is a worker's (pypdfium2 behind the plugin protocol); the native core keeps
        // the list's title and date, as the Python core does when no PDF reader is installed.
        e.title = link_text;
        e.published = parse_date(link_text, zone);
        if (!e.published) e.published = parse_date(date_hint, zone);
        if (!e.published) e.published = date_in_url(url, zone);
        e.language = x.language.empty() ? "und" : x.language;
        e.language_source = x.language.empty() ? "undetermined" : "declared";
        e.method = "link_only";
        return e;
    }
    HtmlDoc doc(decode_body(body, content_type_header));
    bool used = false;
    e.title = doc.read(x.title);
    used |= !e.title.empty();
    if (e.title.empty()) {
        e.title = doc.read({"meta[property='og:title']", "meta[name='twitter:title']"}, {"content"});
        if (e.title.empty()) e.title = doc.read({"title"});
        if (e.title.empty()) e.title = doc.read({"h1"});
    }
    for (const auto& p : x.title_strip) e.title = py_strip(Regex(p).sub("", e.title));
    if (e.title.empty()) e.title = link_text;
    std::string published_text = doc.read(x.published, {"datetime", "content"});
    if (!published_text.empty()) e.published = parse_date(published_text, zone);
    used |= e.published.has_value();
    if (!e.published) {
        std::string meta = doc.read({"meta[property='article:published_time']", "meta[name='pubdate']",
                                     "meta[name='publishdate']", "meta[name='PubDate']",
                                     "meta[itemprop=datePublished]", "meta[name='date']", "time[datetime]",
                                     "meta[property='og:updated_time']"},
                                    {"content", "datetime"});
        if (!meta.empty()) e.published = parse_date(meta, zone);
    }
    e.author = doc.read(x.author);
    for (const auto& selector : x.drop) doc.drop(selector);
    e.body = doc.read(x.body);
    used |= !e.body.empty();
    if (e.body.empty()) e.body = doc.read({"[itemprop=articleBody]", "article", "main", "#content", "#main", "body"});
    xmlNode* scope_text = doc.body() ? doc.body() : doc.root();
    if (!e.published && !x.published_pattern.empty()) {
        if (auto m = Regex(x.published_pattern).search(text_of(scope_text))) e.published = parse_date(m->group(0), zone);
    }
    if (!e.published) {
        e.published = parse_date(date_hint, zone);
        if (!e.published) e.published = parse_date(link_text, zone);
        if (!e.published) e.published = date_in_url(url, zone);
    }
    if (e.author.empty() && !x.author_pattern.empty()) {
        Regex re(x.author_pattern);
        auto m = re.search(e.body);
        if (!m) m = re.search(text_of(scope_text));
        if (m) e.author = py_strip(m->named("author").value_or(m->group(0)));
    }
    for (const auto& p : x.body_redact) e.body = Regex(p).sub(x.redact_with, e.body);
    if (e.author.empty()) e.author = doc.read({"meta[name='author']", "meta[property='article:author']"}, {"content"});
    std::string page_base = url;
    for (xmlNode* b : doc.iter({"base"})) {
        std::string href = attr(b, "href");
        if (!href.empty()) { page_base = url_join(url, py_strip(href)); break; }
    }
    xmlNode* scope = nullptr;
    for (const auto& selector : x.body) {
        for (const Hit& h : doc.select(selector))
            if (h.node) { scope = h.node; break; }
        if (scope) break;
    }
    std::set<std::string> seen;
    for (xmlNode* n : doc.iter({"a", "img"}, scope)) {
        std::string target = attr(n, "href");
        if (target.empty()) target = attr(n, "src");
        if (!target.empty() && !starts_with(target, "javascript:") && !starts_with(target, "mailto:") &&
            !starts_with(target, "#") && !starts_with(target, "data:")) {
            std::string absolute = url_defrag(url_join(page_base, target));
            if (seen.insert(absolute).second) e.links.push_back(absolute);
        }
        if (e.links.size() >= 200) break;
    }
    if (!x.language.empty()) {
        e.language = x.language;
        e.language_source = "declared";
    } else {
        // Detection (lingua) is a worker's; the native core says the language is undetermined.
        e.language = "und";
        e.language_source = "undetermined";
    }
    e.method = used ? "selectors" : "generic";
    return e;
}

}  // namespace ghn
