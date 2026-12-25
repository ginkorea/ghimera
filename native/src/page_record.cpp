#include "page_record.hpp"

#include "graph.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

// The members of `more` that `out` does not have yet.
void add_missing(json::Value& out, const json::Value& more) {
    if (!more.is_object()) return;
    for (const auto& [key, value] : more.members())
        if (!out.has(key)) out.set(key, value);
}

}  // namespace

json::Value extracted_record(const KeptPage& page) {
    json::Array links;
    for (const auto& link : page.links) links.push_back(fields({{"url", link.url}, {"anchor", link.anchor}, {"score", link.score}}));
    auto extracted = fields({{"title", page.title}, {"text", page.text}, {"language", page.language}, {"links", links},
                             {"canonical_url", page.canonical_url ? json::Value(*page.canonical_url) : json::Value()}, {page.parsed_as, page.parse}});
    const auto* read = page.about.find("extracted");
    if (read) add_missing(extracted, *read);
    return record::read("Extracted", extracted);
}

json::Value document_record(const KeptPage& page) {
    auto out = fields({{"url", page.url}, {"sha256", page.sha256}, {"raw", record::pack(page.raw)}, {"extracted", extracted_record(page)}, {"verdict", page.reading.json()},
                       {"duplicate_urls", strings(page.duplicate_urls)}});
    add_missing(out, page.about);
    return record::read("Document", out);
}

void take_about(KeptPage& page) {
    page.scanned.clear();
    page.images.clear();
    const auto* extracted = page.about.find("extracted");
    if (const auto* scan = extracted ? extracted->find("pdf_transcription") : nullptr; scan && scan->is_object()) {
        size_t start = 0;
        for (const auto& one : scan->find("pages")->as_array()) {
            const auto end = start + py_len(one.find("proposal")->str("text"));
            page.scanned.push_back({static_cast<int>(one.find("page")->integer("page_index")), start, end});
            start = end + 2;
        }
    }
    if (const auto* images = page.about.find("images")) page.images = graph::image_readings(images->as_array());
}

KeptPage page_of(const json::Value& document) {
    KeptPage page;
    page.about = document;
    page.url = document.str("url");
    page.sha256 = document.str("sha256");
    page.raw = record::unpack(document.str("raw"));
    if (sha256_hex(page.raw) != page.sha256) throw std::invalid_argument("a kept page's bytes are not those of its digest");
    page.reading = PageReading::from(*document.find("verdict"));
    for (const auto& url : document.find("duplicate_urls")->as_array()) page.duplicate_urls.push_back(url.as_string());
    const auto extracted = *document.find("extracted");
    page.title = extracted.str("title");
    page.text = extracted.str("text");
    page.language = extracted.str("language");
    if (record::given(extracted, "canonical_url")) page.canonical_url = extracted.str("canonical_url");
    for (const auto& link : extracted.find("links")->as_array()) page.links.push_back({link.str("url"), link.str("anchor"), link.find("score")->as_number()});
    for (const char* kind : {"extraction", "document_parse", "source_feed"})
        if (record::given(extracted, kind)) page.parsed_as = kind, page.parse = *extracted.find(kind);
    auto rest = extracted;
    for (const char* own : {"title", "text", "language", "links", "canonical_url", "extraction", "document_parse", "source_feed"}) rest.erase(own);
    for (const char* own : {"url", "sha256", "raw", "verdict", "duplicate_urls"}) page.about.erase(own);
    page.about.set("extracted", rest);
    take_about(page);
    return page;
}

}  // namespace ghn::ai
