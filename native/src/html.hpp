// HTML and feed reading on libxml2, the parser lxml wraps, so a page yields the same tree the
// Python core read. Selectors are CSS (translated to XPath as cssselect does) or "xpath:...".
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "dates.hpp"
#include "media.hpp"
#include "spec.hpp"

typedef struct _xmlDoc xmlDoc;
typedef struct _xmlNode xmlNode;

namespace ghn {

class Regex;

// "" when the selector compiles, else why not.
std::string check_selector(const std::string& selector);
// CSS selector to XPath 1.0 (cssselect's translation for the forms specs use).
std::string css_to_xpath(const std::string& css);

// Decode a response body to UTF-8 as ghimera.watch_extract.decode does (header charset, else
// <meta charset>, else UTF-8; GBK as GB18030, Big5 as Big5-HKSCS, Shift_JIS as CP932).
// `fallback` names the encoding of pages that declare none.
std::string decode_body(const std::string& body, const std::string& content_type_header, std::string* charset = nullptr,
                        const std::string& fallback = {});
bool known_encoding(const std::string& name);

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
    // First selector whose values join to non-empty text, with its matched elements when requested.
    std::string read(const std::vector<std::string>& selectors, const std::vector<std::string>& attributes = {},
                     std::vector<xmlNode*>* matched_elements = nullptr) const;
    // One element's value: the first of these attributes it has, else its text.
    std::string value(xmlNode* node, const std::vector<std::string>& attributes = {}) const;
    void drop(const std::string& selector);
    // Tags whose text never counts, in place of the usual ones.
    void exclude(std::set<std::string> tags) { excluded_ = std::move(tags); }
    const std::set<std::string>& excluded() const;
    std::vector<xmlNode*> iter(const std::vector<std::string>& tags, xmlNode* scope = nullptr) const;
    std::vector<xmlNode*> iter_in(const std::vector<std::string>& tags, const std::vector<xmlNode*>& scopes) const;

private:
    xmlDoc* doc_ = nullptr;
    std::optional<std::set<std::string>> excluded_;
};

// Block-aware text: a newline at block boundaries, whitespace collapsed per line, empty lines dropped.
std::string text_of(xmlNode* node,
                    const std::function<std::optional<std::string>(const xmlNode*)>& substitute = {},
                    const std::set<std::string>* excluded = nullptr);
const std::set<std::string>& block_tags();
// All descendant text, as lxml's text_content().
std::string text_content(xmlNode* node);
std::string attr(xmlNode* node, const char* name);
std::string tag_of(xmlNode* node);
std::optional<std::string> match_author(const Regex& pattern, const std::string& text);

std::string html_base_url(const HtmlDoc& doc, const std::string& url);

// Every anchor's absolute URL (fragment dropped) and text, in page order, once each.
enum class AnchorFragments { remove, preserve };
std::vector<std::pair<std::string, std::string>> anchors(const HtmlDoc& doc, const std::string& base_url,
                                                         AnchorFragments fragments = AnchorFragments::remove);
// (url, title, date text) from RSS 2.0, Atom, a sitemap or a sitemap index. Throws on a DTD.
std::vector<std::tuple<std::string, std::string, std::string>> feed_entries(const std::string& body,
                                                                         const std::string& publisher_feed_url = {},
                                                                         bool prefer_guid = false);

// The same for a JSON Feed (jsonfeed.org). Links are resolved against `base`.
bool is_json_feed(const std::string& body);
std::vector<std::tuple<std::string, std::string, std::string>> json_feed_entries(const std::string& body,
                                                                              const std::string& base);

struct FieldMemory;

struct Extracted {
    std::string title;
    std::optional<ParsedDate> published;
    std::string author, body, language, language_source;
    std::vector<std::string> links;
    std::vector<MediaPosition> media;
    std::string method;  // selectors | generic | pdf | link_only
    std::vector<std::string> missed{};  // the recipe's own selectors that found nothing: title, published, author, body
    std::string page_language{};      // what the page itself says
    std::string page_address{};       // the address its rel=canonical link names
    json::Value language_check{};     // how sure the language is, when it was told from the text
    json::Value reading{};  // how the page was read, when the recipe asks for it
};

Extracted extract_item(const std::string& body, const std::string& content_type_header, const std::string& url,
                       const std::string& link_text, const std::string& date_hint, const Extraction& extraction,
                       const MediaRecipe* media = nullptr, const FieldMemory* memory = nullptr,
                       std::string* charset = nullptr);

struct HtmlMessage {
    std::string id, permalink;
    std::string reply_id, reply_url;
    std::string author_id, author_name;
    Extracted content;
};

std::vector<HtmlMessage> extract_html_messages(const HtmlDoc& doc, const std::string& url,
                                              const HtmlMessages& mapping, const Extraction& extraction,
                                              int& unreadable);

// HTML barrier (challenge, login wall, paywall), as ghimera.http.html_barrier; "" when none.
std::string html_barrier(const std::string& content_type, const std::string& body);

}  // namespace ghn
