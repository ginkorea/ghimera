#include "compat/external.hpp"
#include "html.hpp"

#include <cctype>
#include <functional>
#include <iconv.h>
#include <libxml/HTMLparser.h>
#include <libxml/HTMLtree.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>

#include "json.hpp"
#include "reading.hpp"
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

}  // namespace

const std::set<std::string>& block_tags() {
    static const std::set<std::string> s = {
        "address", "article", "aside", "blockquote", "br", "caption", "dd", "div", "dl", "dt", "figcaption",
        "figure", "h1", "h2", "h3", "h4", "h5", "h6", "header", "hr", "li", "main", "ol", "p", "pre",
        "section", "table", "td", "th", "tr", "ul"};
    return s;
}

namespace {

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
    bool take(char c) {
        if (eof() || s[i] != c) return false;
        ++i;
        return true;
    }
    std::string argument(const std::string& name) {
        if (!take('(')) fail(name + " needs (n)");
        std::string arg;
        while (!eof() && s[i] != ')') arg += s[i++];
        if (!take(')')) fail("unterminated " + name);
        return py_strip(arg);
    }
    // an+b over the number of siblings before (or after) the element.
    std::string series(const std::string& name, const std::string& arg, const std::string& siblings) const {
        static const Regex form("(?i)\\A(?:(?P<odd>odd)|(?P<even>even)|(?P<a>[+-]?[0-9]{0,8})n(?:\\s*(?P<sign>[+-])\\s*(?P<b>[0-9]{1,8}))?|(?P<only>[+-]?[0-9]{1,8}))\\z");
        const auto m = form.search(arg);
        if (!m) fail(name + " needs a number, odd, even or an+b");
        int a = 2, b = m->named("odd") ? 1 : 0;
        if (m->named("only")) { a = 0; b = std::stoi(*m->named("only")); }
        else if (m->named("a")) {
            const auto step = *m->named("a");
            a = step.empty() || step == "+" ? 1 : step == "-" ? -1 : std::stoi(step);
            if (m->named("b")) b = std::stoi(*m->named("sign") + *m->named("b"));
        }
        const auto count = "count(" + siblings + ")", first = std::to_string(b - 1);
        if (!a) return count + " = " + first;
        return count + (a > 0 ? " >= " : " <= ") + first + " and (" + count + " - " + first + ") mod " + std::to_string(std::abs(a)) + " = 0";
    }
    using Compound = std::pair<std::string, std::vector<std::string>>;
    using Chain = std::vector<std::pair<char, Compound>>;
    static std::string condition(const Compound& c) {
        std::string cond = c.first == "*" ? "" : "name() = " + xpath_literal(c.first);
        for (const auto& p : c.second) cond += (cond.empty() ? "" : " and ") + std::string("(") + p + ")";
        return cond.empty() ? "true()" : cond;
    }
    // The element itself ends the chain: every earlier part is looked for backwards.
    static std::string matches(const Chain& chain, size_t length) {
        const auto& [comb, last] = chain[length - 1];
        auto cond = condition(last);
        if (length == 1) return cond;
        const std::string axis = comb == '>' ? "parent::*" : comb == '~' ? "preceding-sibling::*" :
                                 comb == '+' ? "preceding-sibling::*[1]" : "ancestor::*";
        return cond + " and " + axis + "[" + matches(chain, length - 1) + "]";
    }
    std::string one_of(const std::string& name) {
        if (!take('(')) fail(":" + name + " needs (selector)");
        std::string out;
        do {
            ws();
            const auto start = i;
            Chain chain{{' ', compound()}};
            while (const char comb = combinator(')')) chain.emplace_back(comb, compound());
            if (start == i && name != "not") fail(":" + name + " needs a selector");
            out += (out.empty() ? "" : " or ") + matches(chain, chain.size());
        } while (take(','));
        if (!take(')')) fail("unterminated :" + name);
        return out;
    }
    std::string descendant() {
        if (!take('(')) fail(":has needs (selector)");
        std::string out;
        do {
            ws();
            char comb = ' ';
            if (!eof() && (s[i] == '>' || s[i] == '+' || s[i] == '~')) { comb = s[i++]; ws(); }
            const auto start = i;
            out += (out.empty() ? "." : " | .") + step(comb, compound());
            if (start == i) fail(":has needs a selector");
            while ((comb = combinator(')'))) out += step(comb, compound());
        } while (take(','));
        if (!take(')')) fail("unterminated :has");
        return out;
    }
    std::string pseudo(const std::string& name, const std::string& element) {
        const bool typed = ends_with(name, "-of-type");
        const auto siblings = [&](bool after) {
            if (typed && element == "*") fail("*:" + name + " needs an element name");
            return std::string(after ? "following" : "preceding") + "-sibling::" + (typed ? element : "*");
        };
        const auto none = [&](bool after) { return "count(" + siblings(after) + ") = 0"; };
        if (name == "first-child" || name == "first-of-type") return none(false);
        if (name == "last-child" || name == "last-of-type") return none(true);
        if (name == "only-child" || name == "only-of-type") return none(false) + " and " + none(true);
        if (name == "nth-child" || name == "nth-of-type") {
            const auto arg = argument(name);
            static const Regex number("\\A[0-9]{1,9}\\z");
            if (number.search(arg)) return "count(preceding-sibling::" + (typed ? element : "*") + ") = " + std::to_string(std::stoi(arg) - 1);
            return series(name, arg, siblings(false));
        }
        if (name == "nth-last-child" || name == "nth-last-of-type") return series(name, argument(name), siblings(true));
        if (name == "not") return "not(" + one_of(name) + ")";
        if (name == "is" || name == "where" || name == "matches") return one_of(name);
        if (name == "has") return descendant();
        if (name == "root") return "not(parent::*)";
        if (name == "empty") return "not(*) and not(string-length())";
        if (name == "contains" || name == "lang") {
            if (!take('(')) fail(":" + name + " needs (text)");
            const auto text = value();
            ws();
            if (!take(')')) fail("unterminated :" + name);
            if (name == "contains") return "contains(ghn-fold(string(.)), " + xpath_literal(utf8_casefold(text)) + ")";
            return "ancestor-or-self::*[@lang][1][starts-with(concat(translate(@lang, 'ABCDEFGHIJKLMNOPQRSTUVWXYZ', "
                   "'abcdefghijklmnopqrstuvwxyz'), '-'), " + xpath_literal(ascii_lower(text) + "-") + ")]";
        }
        if (name == "link") return "@href and (name() = 'a' or name() = 'area' or name() = 'link')";
        if (name == "checked")
            return "(@selected and name() = 'option') or (@checked and name() = 'input' and (@type = 'checkbox' or @type = 'radio'))";
        static const std::string controls =
            "(name() = 'button' or name() = 'input' or name() = 'select' or name() = 'textarea' or name() = 'option' or "
            "name() = 'optgroup' or name() = 'fieldset')";
        static const std::string off = "@disabled or ancestor::fieldset[@disabled] or (name() = 'option' and parent::optgroup[@disabled])";
        if (name == "disabled") return controls + " and (" + off + ")";
        if (name == "enabled") return controls + " and not(" + off + ")";
        for (const char* never : {"visited", "hover", "active", "focus", "target"})
            if (name == never) return "false()";
        fail("unsupported pseudo-class :" + name);
    }
    // One compound selector: element name and predicates.
    Compound compound() {
        std::string element = "*";
        std::vector<std::string> preds;
        const bool named = !eof() && ident_char(s[i]);
        if (named) element = ident();
        else take('*');
        // ns|name: an HTML page has no namespaces, so a prefix is part of the tag's own name.
        if (i + 1 < s.size() && s[i] == '|' && s[i + 1] != '=') {
            ++i;
            const auto local = take('*') ? std::string("*") : ident();
            if (!named) element = local;
            else {
                preds.push_back(local == "*" ? "starts-with(name(), " + xpath_literal(element + ":") + ")" :
                                               "name() = " + xpath_literal(element + ":" + local));
                element = "*";
            }
        }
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
                std::string name;
                if (!take('*') && s[i] != '|') name = ident();
                if (i + 1 < s.size() && s[i] == '|' && s[i + 1] != '=') {
                    ++i;
                    const auto local = ident();
                    name = name.empty() ? local : "*[name() = " + xpath_literal(name + ":" + local) + "]";
                }
                if (name.empty()) fail("expected a name at " + std::to_string(i));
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
                else if (op == "!=") preds.push_back("not(" + a + ") or " + a + " != " + lit);
                else fail("unsupported attribute operator " + op);
            } else if (c == ':') {
                ++i;
                preds.push_back(pseudo(ascii_lower(ident()), element));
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
    // What joins the next compound to this one; 0 at the end of the selector.
    char combinator(char end) {
        const size_t before = i;
        ws();
        if (eof() || s[i] == ',' || s[i] == end) return 0;
        if (s[i] == '>' || s[i] == '+' || s[i] == '~') { const char comb = s[i++]; ws(); return comb; }
        if (before == i) fail("unexpected '" + std::string(1, s[i]) + "'");
        return ' ';
    }
    static std::string step(char comb, const Compound& c) {
        if (comb == ' ') return "/descendant-or-self::*/" + render(c);
        if (comb == '>') return "/" + render(c);
        if (comb == '~') return "/following-sibling::" + render(c);
        std::string cond = c.first == "*" ? "" : "(name() = " + xpath_literal(c.first) + ") and ";
        std::string r = "*[" + cond + "(position() = 1)";
        for (const auto& p : c.second) r += " and (" + p + ")";
        return "/following-sibling::" + r + "]";
    }
    std::string selector() {
        ws();
        std::string path = ".";
        static const Regex scope("\\A(?i::scope)(?=[\\s>+~,]|\\z)");
        if (scope.search(s.substr(i))) i += 6;
        else path = "descendant-or-self::" + render(compound());
        while (const char comb = combinator(',')) path += step(comb, compound());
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

// :contains ignores case, as lxml's does.
void xpath_fold(xmlXPathParserContextPtr ctx, int arguments) {
    if (arguments != 1) {
        xmlXPathErr(ctx, XPATH_INVALID_ARITY);
        return;
    }
    xmlChar* text = xmlXPathPopString(ctx);
    const auto folded = utf8_casefold(text ? reinterpret_cast<char*>(text) : "");
    if (text) xmlFree(text);
    xmlXPathReturnString(ctx, xmlStrdup(reinterpret_cast<const xmlChar*>(folded.c_str())));
}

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

std::string html_base_url(const HtmlDoc& doc, const std::string& url) {
    for (auto* element : doc.iter({"base"})) {
        const auto href = attr(element, "href");
        if (!href.empty()) return url_join(url, py_strip(href));
    }
    return url;
}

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

bool known_encoding(const std::string& name) {
    iconv_t cd = iconv_open("UTF-8", iconv_name(name).c_str());
    if (cd == reinterpret_cast<iconv_t>(-1)) return false;
    iconv_close(cd);
    return !name.empty();
}

std::string decode_body(const std::string& body, const std::string& header, std::string* charset_out, const std::string& fallback) {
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
    if (charset.empty()) charset = fallback;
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
    xmlXPathRegisterFunc(ctx, reinterpret_cast<const xmlChar*>("ghn-fold"), xpath_fold);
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

std::string HtmlDoc::read(const std::vector<std::string>& selectors, const std::vector<std::string>& attributes,
                          std::vector<xmlNode*>* matched_elements) const {
    if (matched_elements) matched_elements->clear();
    for (const auto& selector : selectors) {
        std::vector<std::string> values;
        const auto matches = select(selector);
        for (const Hit& h : matches) {
            values.push_back(h.node ? value(h.node, attributes) : collapse(h.text));
        }
        std::vector<std::string> kept;
        for (auto& v : values)
            if (!v.empty()) kept.push_back(v);
        std::string text = py_strip(join(kept, "\n"));
        if (!text.empty()) {
            if (matched_elements)
                for (const auto& hit : matches) if (hit.node) matched_elements->push_back(hit.node);
            return text;
        }
    }
    return "";
}

const std::set<std::string>& HtmlDoc::excluded() const { return excluded_ ? *excluded_ : dropped_tags(); }

std::string HtmlDoc::value(xmlNode* node, const std::vector<std::string>& attributes) const {
    for (const auto& name : attributes)
        if (const auto held = attr(node, name.c_str()); !held.empty()) return collapse(held);
    return text_of(node, {}, &excluded());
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

std::vector<xmlNode*> HtmlDoc::iter_in(const std::vector<std::string>& tags,
                                     const std::vector<xmlNode*>& scopes) const {
    if (scopes.empty()) return {};
    const std::set<xmlNode*> matched(scopes.begin(), scopes.end());
    auto found = iter(tags, scopes.size() == 1 ? scopes.front() : nullptr);
    std::erase_if(found, [&](xmlNode* node) {
        for (; node && node->type == XML_ELEMENT_NODE; node = node->parent) {
            if (excluded().count(tag_of(node))) return true;
            if (matched.count(node)) return false;
        }
        return true;
    });
    return found;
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

std::string text_of(xmlNode* element,
                    const std::function<std::optional<std::string>(const xmlNode*)>& substitute,
                    const std::set<std::string>* excluded) {
    if (!element) return {};
    const auto& dropped = excluded ? *excluded : dropped_tags();
    std::string pieces;
    std::function<void(xmlNode*)> walk = [&](xmlNode* node) {
        if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
            if (node->content) pieces += reinterpret_cast<const char*>(node->content);
            return;
        }
        if (node->type != XML_ELEMENT_NODE) return;  // comments and PIs: their text is skipped
        std::string tag = tag_of(node);
        if (dropped.count(tag)) return;
        if (substitute) {
            if (const auto replacement = substitute(node)) {
                pieces += *replacement;
                return;
            }
        }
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

std::optional<std::string> match_author(const Regex& pattern, const std::string& text) {
    const auto match = pattern.search(text);
    if (!match) return std::nullopt;
    return py_strip(match->named("author").value_or(match->group(0)));
}

std::vector<std::pair<std::string, std::string>> anchors(const HtmlDoc& doc, const std::string& base_url,
                                                         AnchorFragments fragments) {
    std::vector<std::pair<std::string, std::string>> found;
    std::set<std::string> seen;
    const auto base = html_base_url(doc, base_url);
    for (xmlNode* a : doc.iter({"a"})) {
        std::string href = py_strip(attr(a, "href"));
        if (href.empty() || starts_with(href, "javascript:") || starts_with(href, "mailto:") ||
            starts_with(href, "tel:") || starts_with(href, "#"))
            continue;
        auto u = url_join(base, href);
        if (fragments == AnchorFragments::remove) u = url_defrag(u);
        if (!seen.insert(u).second) continue;
        found.emplace_back(u, collapse(text_content(a)));
    }
    return found;
}

std::vector<std::tuple<std::string, std::string, std::string>> feed_entries(const std::string& body,
                                                                         const std::string& publisher_feed_url,
                                                                         bool prefer_guid) {
    init_libxml();
    std::string head = ascii_lower(body.substr(0, 4096));
    if (head.find("<!doctype") != std::string::npos || head.find("<!entity") != std::string::npos)
        throw std::invalid_argument("feed declares a DTD or entity; refused");
    const bool syndicated = !publisher_feed_url.empty();
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        xmlReadMemory(body.data(), static_cast<int>(body.size()), syndicated ? publisher_feed_url.c_str() : nullptr,
                      nullptr, XML_PARSE_NONET | XML_PARSE_NOCDATA | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeDoc);
    if (!doc || !xmlDocGetRootElement(doc.get())) throw std::invalid_argument("feed is not well-formed XML");
    if (doc->intSubset || doc->extSubset) throw std::invalid_argument("feed declares a DTD");
    auto local = [](xmlNode* n) { return ascii_lower(reinterpret_cast<const char*>(n->name)); };
    auto* root = xmlDocGetRootElement(doc.get());
    if (syndicated && local(root) != "rss" && local(root) != "rdf" && local(root) != "feed")
        throw std::invalid_argument("expected an RSS or Atom feed; sitemap documents use a sitemap seed");
    auto lead_text = [](xmlNode* n) {
        std::string t;
        for (xmlNode* c = n->children; c && c->type != XML_ELEMENT_NODE; c = c->next)
            if ((c->type == XML_TEXT_NODE || c->type == XML_CDATA_SECTION_NODE) && c->content)
                t += reinterpret_cast<const char*>(c->content);
        return t;
    };
    auto child_value = [&](xmlNode* n, std::initializer_list<const char*> names) -> std::pair<xmlNode*, std::string> {
        for (xmlNode* c = n->children; c; c = c->next) {
            if (c->type != XML_ELEMENT_NODE) continue;
            std::string ln = local(c);
            for (const char* want : names)
                if (ln == want) {
                    std::string t = py_strip(lead_text(c));
                    if (!t.empty()) return {c, std::move(t)};
                }
        }
        return {};
    };
    auto child_text = [&](xmlNode* n, std::initializer_list<const char*> names) {
        return child_value(n, names).second;
    };
    std::vector<std::tuple<std::string, std::string, std::string>> entries;
    auto emit = [&](xmlNode* entry, xmlNode* link_node, std::string link, std::string date) {
        if (syndicated) {
            const std::unique_ptr<xmlChar, decltype(xmlFree)> base(xmlNodeGetBase(doc.get(), link_node), xmlFree);
            link = url_join(base ? reinterpret_cast<const char*>(base.get()) : publisher_feed_url, link);
        }
        entries.emplace_back(std::move(link), child_text(entry, {"title"}), std::move(date));
    };
    std::function<void(xmlNode*)> walk = [&](xmlNode* n) {
        if (n->type == XML_ELEMENT_NODE) {
            std::string name = local(n);
            if (name == "item") {
                auto [link_node, link] = child_value(n, {prefer_guid ? "guid" : "link"});
                if (link.empty()) std::tie(link_node, link) = child_value(n, {prefer_guid ? "link" : "guid"});
                if (!link.empty())
                    emit(n, link_node, std::move(link), syndicated ? child_text(n, {"pubdate", "published"}) :
                                                                    child_text(n, {"pubdate", "date", "published", "updated"}));
            } else if (name == "entry") {
                for (xmlNode* c = n->children; c; c = c->next) {
                    if (c->type == XML_ELEMENT_NODE && local(c) == "link") {
                        std::string rel = attr(c, "rel");
                        if (rel.empty() || rel == "alternate") {
                            auto href = attr(c, "href");
                            if (syndicated) href = py_strip(href);
                            if (!href.empty()) {
                                emit(n, c, std::move(href), syndicated ? child_text(n, {"published"}) :
                                                                         child_text(n, {"published", "updated"}));
                                break;
                            }
                            if (!syndicated) break;
                        }
                    }
                }
            } else if (!syndicated && (name == "url" || name == "sitemap")) {
                std::string loc = child_text(n, {"loc"});
                if (!loc.empty()) entries.emplace_back(loc, "", child_text(n, {"lastmod"}));
            }
        }
        for (xmlNode* c = n->children; c; c = c->next) walk(c);
    };
    walk(root);
    return entries;
}

namespace {

// A marker counts where a word starts: "refresh-captcha" in a page's settings is not "h-captcha".
bool starts_a_word(const std::string& body, const std::string& marker) {
    for (size_t at = body.find(marker); at != std::string::npos; at = body.find(marker, at + 1)) {
        const char before = at ? body[at - 1] : ' ';
        if (!((before >= 'a' && before <= 'z') || (before >= '0' && before <= '9'))) return true;
    }
    return false;
}

bool challenge_markers(const std::string& body) {
    for (const char* marker : {"cf-turnstile", "g-recaptcha", "h-captcha", "<title>just a moment",
                               "<title>access denied", "verify you are human"})
        if (starts_a_word(body, marker)) return true;
    return body.find("captcha-container") != std::string::npos;
}

void clear_example_text(xmlNode* node) {
    for (auto* child = node->children; child; child = child->next) {
        if (child->type == XML_TEXT_NODE) {
            xmlNodeSetContent(child, BAD_CAST "");
        } else if (child->type == XML_ELEMENT_NODE && tag_of(child) != "script" && tag_of(child) != "style") {
            clear_example_text(child);
        }
    }
}

bool challenge_outside_examples(const std::string& body) {
    if (body.find("<article") == std::string::npos) return true;
    try {
        HtmlDoc doc(body);
        const auto examples = doc.select("article pre, article code");
        if (examples.empty()) return true;
        for (const auto& example : examples)
            if (example.node) clear_example_text(example.node);
        std::unique_ptr<xmlBuffer, decltype(&xmlBufferFree)> buffer(xmlBufferCreate(), &xmlBufferFree);
        auto* root = doc.root();
        if (!buffer || !root || htmlNodeDump(buffer.get(), root->doc, root) <= 0) return true;
        return challenge_markers(ascii_lower(reinterpret_cast<const char*>(xmlBufferContent(buffer.get()))));
    } catch (const std::runtime_error&) {
        return true;
    }
}

}  // namespace

std::string html_barrier(const std::string& content_type, const std::string& content) {
    if (content_type != "text/html" && content_type != "application/xhtml+xml") return "";
    constexpr size_t inspection_bytes = 200000;
    std::string body = ascii_lower(utf8_sanitize(content.substr(0, inspection_bytes)));
    if (body.find("type=") != std::string::npos && body.find("password") != std::string::npos &&
        body.find("sign in to continue") != std::string::npos)
        return "login_wall";
    if (body.find("subscribe to continue reading") != std::string::npos ||
        body.find("data-paywall=\"true\"") != std::string::npos)
        return "paywall";
    if (body.find("<title>security check - substation</title>") != std::string::npos &&
        body.find("document.cookie") != std::string::npos && body.find("__substation_pow") != std::string::npos)
        return "challenge_not_solved";
    if (challenge_markers(body) && (content.size() > inspection_bytes || challenge_outside_examples(body)))
        return "challenge_not_solved";
    return "";
}

Extracted extract_item(const std::string& body, const std::string& content_type_header, const std::string& url,
                       const std::string& link_text, const std::string& date_hint, const Extraction& x,
                       const MediaRecipe* media, const FieldMemory* memory, std::string* charset) {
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
    const bool cut = x.max_input_bytes && body.size() > static_cast<size_t>(x.max_input_bytes);
    std::string encoding;
    const auto page = decode_body(cut ? body.substr(0, static_cast<size_t>(x.max_input_bytes)) : body, content_type_header,
                                  &encoding, x.default_encoding);
    if (charset) *charset = encoding;
    HtmlDoc doc(page);
    const auto date = [&](const std::string& text) { return parse_date(x.all_date_forms ? utf8_nfkc(text) : text, zone); };
    auto fields = json::Value::object();
    // A configured field: what its selectors find, else the element most like the one they used to find.
    const auto field = [&](const char* name, const std::vector<std::string>& selectors,
                           const std::vector<std::string>& attributes = {}, std::vector<xmlNode*>* elements = nullptr) {
        std::vector<xmlNode*> found;
        auto value = doc.read(selectors, attributes, &found);
        if (selectors.empty()) return value;
        const char* status = "direct";
        if (memory && !found.empty()) memory->save(name, fingerprint(found.front()));
        if (value.empty()) {
            status = "missing";
            const bool matched = memory && std::any_of(selectors.begin(), selectors.end(),
                                                       [&](const auto& selector) { return !doc.select(selector).empty(); });
            const auto held = memory && !matched ? memory->load(name) : std::nullopt;
            if (auto* again = held ? find_again(doc.root(), *held, x.relocate_min_percent) : nullptr)
                if (value = doc.value(again, attributes); !value.empty()) { found = {again}; status = "relocated"; }
        }
        if (value.empty()) e.missed.push_back(name);
        fields.set(name, status);
        if (elements) *elements = std::move(found);
        return value;
    };
    bool used = false;
    e.title = field("title", x.title);
    used |= !e.title.empty();
    if (e.title.empty()) {
        static const auto card = std::string("meta[name='") + compat::external::card_title + "']";
        e.title = doc.read({"meta[property='og:title']", card}, {"content"});
        if (e.title.empty()) e.title = doc.read({"title"});
        if (e.title.empty()) e.title = doc.read({"h1"});
    }
    for (const auto& p : x.title_strip) e.title = py_strip(Regex(p).sub("", e.title));
    const bool titled = !e.title.empty();
    if (e.title.empty()) e.title = link_text;
    std::string published_text = field("published", x.published, {"datetime", "content"});
    if (!published_text.empty()) e.published = date(published_text);
    used |= e.published.has_value();
    if (!published_text.empty() && !e.published) e.missed.push_back("published");
    if (!e.published) {
        std::string meta = doc.read({"meta[property='article:published_time']", "meta[name='pubdate']",
                                     "meta[name='publishdate']", "meta[name='PubDate']",
                                     "meta[itemprop=datePublished]", "meta[name='date']", "time[datetime]",
                                     "meta[property='og:updated_time']"},
                                    {"content", "datetime"});
        if (!meta.empty()) e.published = date(meta);
    }
    e.author = field("author", x.author);
    for (const auto& selector : x.drop) doc.drop(selector);
    static const std::set<std::string> never_text{"script", "style", "noscript", "template"};
    if (x.excluded_tags) {
        auto tags = never_text;
        tags.insert(x.excluded_tags->begin(), x.excluded_tags->end());
        doc.exclude(std::move(tags));
    }
    std::vector<xmlNode*> body_elements;
    e.body = field("body", x.body, {}, &body_elements);
    const bool own_body = !e.body.empty();
    used |= own_body;
    if (e.body.empty()) {
        static const std::vector<std::string> usual{"[itemprop=articleBody]", "article", "main", "#content", "#main", "body"};
        e.body = doc.read(x.generic_body.empty() ? usual : x.generic_body, {}, &body_elements);
    }
    xmlNode* scope_text = doc.body() ? doc.body() : doc.root();
    // Link and image evidence still works for pages with no extractable text.
    // A text-only XPath result does not identify a DOM scope for links.
    if (e.body.empty() && body_elements.empty() && scope_text) body_elements.push_back(scope_text);
    if (!e.published && !x.published_pattern.empty()) {
        if (auto m = Regex(x.published_pattern).search(text_of(scope_text))) e.published = date(m->group(0));
    }
    if (!e.published) {
        e.published = date(date_hint);
        if (!e.published) e.published = date(link_text);
        if (!e.published) e.published = date_in_url(url, zone);
    }
    if (e.author.empty() && !x.author_pattern.empty()) {
        Regex re(x.author_pattern);
        auto author = match_author(re, e.body);
        if (!author) author = match_author(re, text_of(scope_text));
        if (author) e.author = std::move(*author);
    }
    const auto page_base = html_base_url(doc, url);
    auto attempts = json::Value::array();
    std::string reader = "quick", unpruned;
    if (x.strong_reader) {
        const auto attempt = [&](const char* tier, const char* outcome, size_t chars) {
            auto one = json::Value::object();
            one.set("reader", tier);
            one.set("outcome", outcome);
            one.set("chars", static_cast<long long>(chars));
            attempts.push(std::move(one));
        };
        const auto chars = py_len(e.body);
        // Text found by the site's own selectors is what it is, however short.
        const bool thin = !own_body && (!titled || chars < static_cast<size_t>(x.strong_reader->min_text_chars));
        attempt("quick", thin ? "thin" : "read", chars);
        if (thin || x.strong_reader->always) {
            auto clutter = doc.excluded();
            clutter.insert(never_text.begin(), never_text.end());
            clutter.insert({"nav", "footer", "header", "aside", "form", "iframe"});
            // The general selectors may have stopped at a teaser, so a thin page is searched whole.
            std::vector<std::vector<xmlNode*>> scopes;
            if (x.strong_reader->always && !body_elements.empty()) scopes.push_back(body_elements);
            if (thin && scope_text) scopes.push_back({scope_text});
            for (auto& from : scopes) {
                auto strong = strong_text(from, *x.strong_reader, clutter, page_base);
                const bool better = !strong.text.empty() && (x.strong_reader->always || py_len(strong.text) > chars);
                attempt("strong", strong.timed_out ? "timeout" : strong.text.empty() ? "empty" : better ? "read" : "no_better", py_len(strong.text));
                if (better) {
                    e.body = std::move(strong.text);
                    unpruned = std::move(strong.unpruned);
                    body_elements = std::move(from);
                    reader = "strong";
                }
                if (better || strong.timed_out) break;
            }
        }
    }
    for (const auto& p : x.body_redact) e.body = Regex(p).sub(x.redact_with, e.body);
    size_t omitted_chars = 0;
    if (const auto chars = x.max_text_chars ? py_len(e.body) : 0; chars > static_cast<size_t>(x.max_text_chars)) {
        omitted_chars = chars - static_cast<size_t>(x.max_text_chars);
        e.body = py_prefix(e.body, static_cast<size_t>(x.max_text_chars));
    }
    if (e.author.empty()) e.author = doc.read({"meta[name='author']", "meta[property='article:author']"}, {"content"});
    if (media && media->capture) {
        xmlNode* media_scope = nullptr;
        for (const auto& selector : x.body) {
            for (const auto& hit : doc.select(selector))
                if (hit.node) { media_scope = hit.node; break; }
            if (media_scope) break;
        }
        if (!media_scope) {
            for (const auto& hit : doc.select("article, main, [itemprop=articleBody]")) {
                if (hit.node) { media_scope = hit.node; break; }
            }
        }
        e.media = find_media(doc, page_base, *media, {}, media_scope ? media_scope : scope_text);
    }
    std::set<std::string> seen;
    const auto permalink = url_defrag(url);
    const auto max_links = static_cast<size_t>(x.max_links ? x.max_links : 200);
    auto link_words = json::Value::array();
    int omitted_links = 0;
    for (xmlNode* n : doc.iter_in({"a", "img"}, body_elements)) {
        std::string target = attr(n, "href");
        if (target.empty()) target = attr(n, "src");
        if (!target.empty() && !starts_with(target, "#")) {
            std::string absolute = url_join(page_base, target);
            if (absolute != permalink && is_authored_http_url(absolute) && seen.insert(absolute).second) {
                if (e.links.size() == max_links) { ++omitted_links; continue; }
                if (x.link_words) {
                    auto words = collapse(text_content(n));
                    if (words.empty())
                        for (auto* image : doc.iter({"img"}, n)) if (words = collapse(attr(image, "alt")); !words.empty()) break;
                    auto link = json::Value::object();
                    link.set("url", absolute);
                    link.set("words", py_prefix(words, 300));
                    link_words.push(std::move(link));
                }
                e.links.push_back(std::move(absolute));
            }
        }
        if (e.links.size() >= max_links && !x.records_reading()) break;
    }
    e.page_language = collapse(attr(doc.root(), "lang"));
    if (const auto held = doc.read({"link[rel~='canonical'][href]"}, {"href"}); !held.empty())
        if (auto canonical = url_defrag(url_join(page_base, held)); is_authored_http_url(canonical)) e.page_address = std::move(canonical);
    if (!x.language.empty()) {
        e.language = x.language;
        e.language_source = "declared";
    } else {
        // Detection (lingua) is a worker's; the native core says the language is undetermined.
        e.language = "und";
        e.language_source = "undetermined";
    }
    e.method = used ? "selectors" : "generic";
    if (x.records_reading()) {
        auto& r = e.reading = json::Value::object();
        r.set("schema", "ghimera.reading/1");
        r.set("reader", reader);
        r.set("selection", !own_body ? "generic" : fields.str("body") == "relocated" ? "relocated" : "profile");
        if (fields.size()) r.set("fields", std::move(fields));
        r.set("source_sha256", sha256_hex(body));
        r.set("text_sha256", sha256_hex(e.body));
        r.set("rules_sha256", x.revision);
        r.set("encoding", encoding);
        int undecodable = 0;
        for (size_t at = page.find("\uFFFD"); at != std::string::npos; at = page.find("\uFFFD", at + 3)) ++undecodable;
        r.set("undecodable_chars", undecodable);
        if (!e.page_language.empty()) r.set("declared_language", e.page_language);
        if (!e.page_address.empty()) r.set("canonical_url", e.page_address);
        if (reader == "strong") r.set("unpruned_sha256", sha256_hex(unpruned));
        if (cut) r.set("omitted_bytes", static_cast<long long>(body.size()) - x.max_input_bytes);
        if (omitted_chars) r.set("omitted_text_chars", static_cast<long long>(omitted_chars));
        if (omitted_links) r.set("omitted_links", omitted_links);
        if (attempts.size()) r.set("attempts", std::move(attempts));
        if (x.link_words) r.set("links", std::move(link_words));
    }
    return e;
}

bool is_json_feed(const std::string& body) {
    const auto start = body.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
    return start != std::string::npos && body[start] == '{';
}

std::vector<std::tuple<std::string, std::string, std::string>> json_feed_entries(const std::string& body,
                                                                              const std::string& base) {
    const auto feed = json::parse(body.substr(body.find('{')));
    const auto* items = feed.find("items");
    if (feed.str("version").find("jsonfeed.org/version/") == std::string::npos || !items || !items->is_array())
        throw std::invalid_argument("expected a JSON Feed; other JSON uses an api seed or a thread with format json");
    const auto text = [](const json::Value& row, const char* name) {
        const auto* value = row.find(name);
        return value && value->is_string() ? py_strip(value->as_string()) : std::string{};
    };
    std::vector<std::tuple<std::string, std::string, std::string>> entries;
    for (const auto& item : items->as_array()) {
        if (!item.is_object()) continue;
        auto link = text(item, "url");
        if (link.empty()) link = text(item, "external_url");
        if (link.empty() && (starts_with(text(item, "id"), "http://") || starts_with(text(item, "id"), "https://"))) link = text(item, "id");
        if (link.empty()) continue;
        auto date = text(item, "date_published");
        if (date.empty()) date = text(item, "date_modified");
        entries.emplace_back(url_defrag(url_join(base, link)), text(item, "title"), std::move(date));
    }
    return entries;
}

std::vector<HtmlMessage> extract_html_messages(const HtmlDoc& doc, const std::string& url,
                                              const HtmlMessages& mapping, const Extraction& extraction,
                                              int& unreadable) {
    std::vector<xmlNode*> rows;
    for (const auto& hit : doc.select(mapping.row)) {
        if (hit.node) rows.push_back(hit.node);
    }
    const std::set<const xmlNode*> row_nodes(rows.begin(), rows.end());
    auto belongs_to = [&](xmlNode* element, const xmlNode* row) {
        for (; element; element = element->parent) {
            if (element == row) return true;
            if (row_nodes.contains(element)) return false;
        }
        return false;
    };
    auto field = [&](const std::string& selector, xmlNode* row) -> xmlNode* {
        if (!selector.empty())
            for (const auto& hit : doc.select(selector, row))
                if (belongs_to(hit.node, row)) return hit.node;
        return nullptr;
    };
    const auto scoped_text = [&](xmlNode* element, xmlNode* row) {
        return text_of(element, [&](const xmlNode* node) -> std::optional<std::string> {
            if (node != row && row_nodes.contains(node)) return "";
            return std::nullopt;
        });
    };
    static const Regex message_id(R"(\A[A-Za-z0-9._~-]{1,128}\z)");
    std::optional<Regex> id_pattern;
    if (!mapping.id_pattern.empty()) id_pattern.emplace(mapping.id_pattern);
    const auto normalized_id = [&](std::string value) {
        if (id_pattern) {
            const auto match = id_pattern->search(value);
            value = match ? match->named("id").value_or("") : "";
        }
        return message_id.search(value) ? value : "";
    };
    std::vector<HtmlMessage> messages;
    std::vector<Regex> redactions;
    for (const auto& pattern : extraction.body_redact) redactions.emplace_back(pattern);
    const auto page_base = html_base_url(doc, url);
    for (auto* row : rows) {
        HtmlMessage message;
        auto* id_node = mapping.id_selector.empty() ? row : field(mapping.id_selector, row);
        message.id = normalized_id(attr(id_node, mapping.id_attribute.c_str()));
        auto* body = field(mapping.body, row);
        if (message.id.empty() || !body) { ++unreadable; continue; }
        if (!mapping.parent_attribute.empty()) {
            auto parent = normalized_id(attr(row, mapping.parent_attribute.c_str()));
            if (parent != message.id) message.reply_id = std::move(parent);
        } else if (!mapping.reply.empty()) {
            xmlNode* reply = nullptr;
            for (const auto& hit : doc.select(mapping.reply, row)) {
                if (!belongs_to(hit.node, row)) continue;
                if (reply) { reply = nullptr; break; }
                reply = hit.node;
            }
            auto href = py_strip(attr(reply, "href"));
            auto parent = normalized_id(attr(reply, mapping.reply_id_attribute.c_str()));
            if (!href.empty() && !parent.empty() && parent != message.id) {
                message.reply_id = std::move(parent);
                message.reply_url = url_join(url, href);
            }
        }
        if (auto* author = field(mapping.author, row)) {
            if (!mapping.author_id_attribute.empty()) {
                auto id = attr(author, mapping.author_id_attribute.c_str());
                if (message_id.search(id)) message.author_id = std::move(id);
            }
            message.author_name = py_prefix(collapse(scoped_text(author, row)), 300);
        }
        auto& ex = message.content;
        ex.body = scoped_text(body, row);
        for (const auto& pattern : redactions) ex.body = pattern.sub(extraction.redact_with, ex.body);
        auto permalink = py_strip(attr(field(mapping.permalink, row), "href"));
        if (!permalink.empty()) message.permalink = url_join(url, permalink);
        auto datetime = attr(field(mapping.published, row), "datetime");
        if (!datetime.empty()) ex.published = parse_date(datetime, extraction.timezone);
        std::vector<std::string> candidates;
        for (auto* link : doc.iter({"a"}, body)) {
            if (!belongs_to(link, row)) continue;
            auto target = py_strip(attr(link, "href"));
            if (!target.empty() && !starts_with(target, "#"))
                candidates.push_back(url_join(page_base, target));
        }
        append_http_links(ex.links, candidates, 200);
        append_http_links(ex.links, plain_http_links(ex.body), 200);
        if (py_strip(ex.body).empty() && ex.links.empty()) { ++unreadable; continue; }
        ex.language = extraction.language.empty() ? "und" : extraction.language;
        ex.language_source = extraction.language.empty() ? "undetermined" : "declared";
        ex.method = "html_messages";
        messages.push_back(std::move(message));
    }
    return messages;
}

}  // namespace ghn
