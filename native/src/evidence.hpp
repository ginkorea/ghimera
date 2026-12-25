// Pages kept for a question, and what of them an AI is shown or may cite. Every quote is a span of
// the page's own text, bound to the page's bytes and text by digest; an AI names a span by its
// number and never writes the quote itself.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "ai.hpp"
#include "chars.hpp"
#include "json.hpp"
#include "model_config.hpp"

namespace ghn::ai {

// What the judge made of a page. It guides the run and never drops a page.
struct PageReading {
    struct Lead { std::string kind, value; std::optional<std::string> why; };  // query | link
    struct Name { std::string kind, text; };
    std::string decision, kind, publisher, language, reason;  // decision: accept | hold | reject
    std::optional<std::string> date;
    std::string relevance;  // direct | supporting | background | unrelated | unjudged, or empty
    std::string subject, contribution;
    std::vector<std::string> informs;  // ids of the questions it helps with
    std::vector<Lead> follow;
    std::vector<Name> names;
    json::Value call;  // the call that gave it

    std::string grade() const;
    int answer_rank() const;  // the order answers use pages in; -1 keeps the page out of answers
    json::Value json() const;
    static PageReading from(const json::Value& reply);  // a reply already held to its shape
};

struct PageLink {
    std::string url, anchor;
    double score = 0;
};

struct KeptPage {
    std::string url, sha256, raw;  // sha256 of raw, the bytes as fetched
    std::string title, text, language;
    std::optional<std::string> canonical_url;
    std::vector<PageLink> links;
    std::string parsed_as = "extraction";  // extraction | document_parse | source_feed
    json::Value parse;                     // how the text was read, bound to raw and text
    struct ScannedPage { int index = 0; size_t start = 0, end = 0; };
    std::vector<ScannedPage> scanned;  // set when the text is a reviewed transcription of a scanned PDF
    std::vector<json::Value> images;   // ghimera.graph-visual-reading/1: words and reviewed claims from its images
    PageReading reading;
    std::vector<std::string> duplicate_urls;
    json::Value about = json::Value::object();     // what else its Document record holds, such as `transport` or `extracted.byline`
    json::Value response = json::Value::object();  // status, content_type and headers it came with

    std::string identity() const;
};

json::Value page_citation(const KeptPage& page, const Chars& text, size_t start, size_t end);
json::Value image_citation(const KeptPage& page, const json::Value& image, size_t span);
std::string citation_id(const json::Value& citation);
bool visual_citation(const json::Value& citation);
// Whether the citation is exactly a span of this page, its bytes, its text and its address.
bool citation_matches(const json::Value& citation, const KeptPage& page);

struct EvidenceContext {
    struct Window {
        std::string id;
        json::Value citation;
    };
    std::vector<Window> windows;
    json::Value documents = json::Value::array(), omitted_documents = json::Value::array();

    json::Value json() const;
    bool visual() const;
};

// The pieces of the pages one call shows: required citations first, then the windows that share most
// words with the intent, within the limits; whatever does not fit is counted, never dropped silently.
EvidenceContext select_context(const ContextRules& rules, const std::string& intent, const std::vector<const KeptPage*>& pages,
                               const std::vector<json::Value>& required = {});

// Puts the quotes in place of the citation numbers of an assessment or an answer. A number that was
// not in this call's context is refused as unsupported_answer.
json::Value with_quotes(const json::Value& reply, const EvidenceContext& context);

}  // namespace ghn::ai
