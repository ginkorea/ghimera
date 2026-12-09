// HTML and feed reading on libxml2, the parser lxml wraps, so a page yields the same tree the
// Python core read. Selectors are CSS (translated to XPath as cssselect does) or "xpath:...".
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "dates.hpp"
#include "spec.hpp"

typedef struct _xmlDoc xmlDoc;
typedef struct _xmlNode xmlNode;

namespace ghn {

// "" when the selector compiles, else why not.
std::string check_selector(const std::string& selector);
// CSS selector to XPath 1.0 (cssselect's translation for the forms specs use).
std::string css_to_xpath(const std::string& css);

// Decode a response body to UTF-8 as ghimera.watch_extract.decode does (header charset, else
// <meta charset>, else UTF-8; GBK as GB18030, Big5 as Big5-HKSCS, Shift_JIS as CP932).
std::string decode_body(const std::string& body, const std::string& content_type_header, std::string* charset = nullptr);

struct Hit {
    xmlNode* node = nullptr;  // an element, or null for a string result
    std::string text;         // the string result (attribute value, text node, scalar)
};

class HtmlDoc {
public:
    explicit HtmlDoc(const std::string& utf8_text);
    ~HtmlDoc();
    HtmlDoc(const HtmlDoc&) = delete;
    HtmlDoc& operator=(const HtmlDoc&) = delete;

    xmlNode* root() const;
    xmlNode* body() const;
    std::vector<Hit> select(const std::string& selector, xmlNode* context = nullptr) const;
    // _read: first selector whose values join to non-empty text.
    std::string read(const std::vector<std::string>& selectors, const std::vector<std::string>& attributes = {}) const;
    void drop(const std::string& selector);
    std::vector<xmlNode*> iter(const std::vector<std::string>& tags, xmlNode* scope = nullptr) const;

private:
    xmlDoc* doc_ = nullptr;
};

// Block-aware text: a newline at block boundaries, whitespace collapsed per line, empty lines dropped.
std::string text_of(xmlNode* node);
// All descendant text, as lxml's text_content().
std::string text_content(xmlNode* node);
std::string attr(xmlNode* node, const char* name);
std::string tag_of(xmlNode* node);

// Every anchor's absolute URL (fragment dropped) and text, in page order, once each.
std::vector<std::pair<std::string, std::string>> anchors(const HtmlDoc& doc, const std::string& base_url);
// (url, title, date text) from RSS 2.0, Atom, a sitemap or a sitemap index. Throws on a DTD.
std::vector<std::tuple<std::string, std::string, std::string>> feed_entries(const std::string& body);

struct Extracted {
    std::string title;
    std::optional<ParsedDate> published;
    std::string author, body, language, language_source;
    std::vector<std::string> links;
    std::string method;  // selectors | generic | pdf | link_only
};

Extracted extract_item(const std::string& body, const std::string& content_type_header, const std::string& url,
                       const std::string& link_text, const std::string& date_hint, const Extraction& extraction);

// HTML barrier (challenge, login wall, paywall), as ghimera.http.html_barrier; "" when none.
std::string html_barrier(const std::string& content_type, const std::string& body);

}  // namespace ghn
