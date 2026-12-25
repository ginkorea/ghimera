// What goes into the store of kept evidence: its configuration, the pages, and their passages.
#include <algorithm>
#include <deque>
#include <set>

#include "chars.hpp"
#include "corpus.hpp"
#include "spec.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::corpus {
namespace {

using json::Value;
using strict::refuse;

[[noreturn]] void not_a_page(const std::string& why) { throw CorpusError("this is not a page as Ghimera keeps them: " + why); }

const Value& member(const Value& record, const char* key) {
    const auto* value = record.is_object() ? record.find(key) : nullptr;
    if (!value) not_a_page(std::string("it has no ") + key);
    return *value;
}

const std::string& words(const Value& record, const char* key, bool may_be_empty = false) {
    const auto& value = member(record, key);
    if (!value.is_string() || (!may_be_empty && value.as_string().empty())) not_a_page(std::string(key) + " is missing or no text");
    return value.as_string();
}

const Value* held(const Value& record, const char* key) {
    const auto* value = record.find(key);
    return value && !value->is_null() ? value : nullptr;
}

// Python writes a record's fields in one order, and digests depend on it. "?" marks a field that is
// left out when it has nothing to say.
void in_order(const Value& record, const char* name, std::initializer_list<const char*> fields) {
    if (!record.is_object()) not_a_page(std::string(name) + " is not a table");
    auto at = record.members().begin();
    for (const std::string field : fields) {
        const bool optional = field.back() == '?';
        const bool here = at != record.members().end() && at->first == field.substr(0, field.size() - optional);
        if (here) ++at;
        else if (!optional) not_a_page(std::string(name) + " has no " + field + " in its place");
    }
    if (at != record.members().end()) not_a_page(std::string(name) + " has an unknown field, or one out of place: " + at->first);
}

// One text of a page that passages are cut from: the page's own, or what a picture says or shows.
struct Reading {
    Reading(std::string kind_, std::string text_, Value image_ = {}, Value claim_ = {}, Value regions_ = Value::array())
        : kind(std::move(kind_)), text(std::move(text_)), image(std::move(image_)), claim(std::move(claim_)), regions(std::move(regions_)), chars(text) {}
    std::string kind, text;
    Value image, claim, regions;
    std::vector<std::pair<Value, std::pair<size_t, size_t>>> pages;
    Chars chars;
};

std::deque<Reading> readings(const Original& document) {
    std::deque<Reading> out;
    const auto& extracted = member(document.record, "extracted");
    const auto* reviewed = held(extracted, "pdf_transcription");
    auto& main = out.emplace_back(reviewed ? "reviewed_pdf_transcription" : "native", document.text);
    if (reviewed) {
        size_t from = 0;
        for (const auto& page : member(*reviewed, "pages").as_array()) {
            std::vector<std::string> lines;
            for (const auto& line : member(member(page, "proposal"), "lines").as_array()) lines.push_back(line.as_string());
            const auto to = from + py_len(join(lines, "\n"));
            main.pages.push_back({member(member(page, "page"), "page_index"), {from, to}});
            from = to + 2;
        }
        if (from != main.chars.size() + 2) not_a_page("its reviewed pages are not its text");
    }
    if (const auto* images = document.record.find("images"))
        for (const auto& image : images->as_array()) {
            const auto& sha = member(image, "sha256");
            std::vector<std::string> spans;
            auto regions = Value::array();
            for (const auto& span : member(member(image, "ocr"), "spans").as_array()) {
                spans.push_back(words(span, "text"));
                regions.push(member(span, "region"));
            }
            out.emplace_back("image_ocr", join(spans, " "), sha, Value(), std::move(regions));
            if (const auto* interpretation = held(image, "interpretation")) {
                long long position = 0;
                for (const auto& claim : member(*interpretation, "claims").as_array())
                    out.emplace_back("visual_claim", words(claim, "text"), sha, position++, member(claim, "regions"));
            }
        }
    return out;
}

Passage cut(const Original& document, const Reading& reading, size_t from, size_t to) {
    Passage p;
    p.document_id = document.id;
    p.url = document.url;
    p.language = document.language;
    p.kind = reading.kind;
    p.text = reading.chars.slice(from, to);
    p.record = object({{"document_id", p.document_id}, {"source_url", p.url}, {"source_sha256", document.sha256}, {"kind", p.kind},
                       {"image_sha256", reading.image}, {"claim_index", reading.claim}, {"start", from}, {"end", to}, {"text", p.text},
                       {"language", p.language}, {"regions", reading.regions}});
    auto pages = Value::array();
    for (const auto& [index, span] : reading.pages)
        if (from < span.second && to > span.first) pages.push(index);
    if (pages.size()) p.record.set("page_indices", std::move(pages));
    return p;
}

}  // namespace

std::string from_base64(const std::string& text) {
    std::string out;
    uint32_t bits = 0;
    int ready = 0;
    const auto padding = text.size() - (text.find_last_not_of('=') + 1);
    for (const char c : std::string_view(text).substr(0, text.size() - padding)) {
        const int value = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                          : c == '-' || c == '+' ? 62 : c == '_' || c == '/' ? 63 : -1;
        if (value < 0) throw CorpusError("kept bytes are not base64");
        bits = bits << 6 | static_cast<uint32_t>(value);
        if ((ready += 6) >= 8) out += static_cast<char>(bits >> (ready -= 8) & 0xFF);
    }
    if (text.size() % 4 || padding > 2) throw CorpusError("kept bytes are not base64");
    return out;
}

CorpusConfig read_corpus_config(const Value& raw) {
    Fields m(raw, "store");
    CorpusConfig c;
    const bool two = m.one_of("schema", {"ghimera.corpus/1", "ghimera.corpus/2"}) == "ghimera.corpus/2";
    c.directory = m.absolute_path("directory");
    c.encoder = ai::read_embedding_service(m.need("encoder"), "store.encoder");
    m.put("encoder", c.encoder.record);
    c.query_encoder = ai::read_embedding_service(m.need("query_encoder"), "store.query_encoder");
    m.put("query_encoder", c.query_encoder.record);
    c.chunk_chars = m.count("chunk_chars");
    c.overlap_chars = m.count("overlap_chars", 0);
    c.max_documents = m.count("max_documents");
    c.max_chunks = m.count("max_chunks");
    c.max_document_bytes = m.count("max_document_bytes");
    c.max_stored_document_bytes = m.count("max_stored_document_bytes");
    c.max_vector_bytes = m.count("max_vector_bytes");
    c.max_audit_entries = m.count("max_audit_entries");
    c.max_audit_bytes = m.count("max_audit_bytes");
    c.max_encoding_calls = m.count("max_encoding_calls_per_append");
    c.max_encoding_chars = m.count("max_encoding_chars_per_append");
    c.max_query_chars = m.count("max_query_chars");
    c.max_top_k = m.count("max_top_k");
    c.search_candidates = m.count("search_candidates");
    c.minimum_cosine = m.cosine("minimum_cosine");
    const auto neighbors = m.count("hnsw_neighbors"), construction = m.count("hnsw_construction"), search = m.count("hnsw_search");
    c.database_timeout_seconds = m.above_zero("database_timeout_seconds");
    c.operation_timeout_seconds = m.above_zero("operation_timeout_seconds");
    if (const auto* raw_recovery = m.get("encoding_recovery")) {
        Fields r(*raw_recovery, "store.encoding_recovery");
        r.one_of("schema", {"ghimera.encoding-recovery/1"});
        c.recovery = EncodingRecovery{r.count("max_calls"), r.count("max_input_chars"), r.count("max_stored_bytes")};
        r.finish();
        m.put("encoding_recovery", r.out());
    }
    if (const auto* raw_reranking = m.get("reranking")) {
        c.reranking = read_rerank_policy(*raw_reranking, "store.reranking");
        m.put("reranking", c.reranking->record);
    }
    m.finish();
    if (two != c.reranking.has_value()) refuse("store.reranking", "goes with ghimera.corpus/2, and only it");
    const auto& e = c.encoder;
    const auto& q = c.query_encoder;
    if (e.model_id != q.model_id || e.revision != q.revision || e.dimensions != q.dimensions)
        refuse("store.query_encoder", "has the same model_id, revision and dimensions as encoder");
    const auto prefix = static_cast<long long>(py_len(e.text_prefix)), query_prefix = static_cast<long long>(py_len(q.text_prefix));
    if (c.overlap_chars >= c.chunk_chars) refuse("store.overlap_chars", "is below chunk_chars");
    if (c.chunk_chars + prefix > e.max_text_chars) refuse("store.chunk_chars", "with encoder.text_prefix is over encoder.max_text_chars");
    if (c.max_query_chars + query_prefix > std::min(q.max_text_chars, q.max_input_chars))
        refuse("store.max_query_chars", "with query_encoder.text_prefix is over query_encoder.max_text_chars or max_input_chars");
    if (c.search_candidates < c.max_top_k) refuse("store.search_candidates", "is at least max_top_k");
    if (construction < neighbors) refuse("store.hnsw_construction", "is at least hnsw_neighbors");
    if (search < c.search_candidates) refuse("store.hnsw_search", "is at least search_candidates");
    if (c.max_document_bytes > c.max_stored_document_bytes) refuse("store.max_document_bytes", "is at most max_stored_document_bytes");
    c.record = m.out();
    return c;
}

CorpusConfig load_corpus_config(const std::string& path) {
    const auto text = read_file(path);
    return read_corpus_config(ends_with(path, ".json") ? json::parse(text) : toml_to_json(text));
}

std::string CorpusConfig::identity() const {
    auto lasting = record;
    lasting.erase("directory");
    return record_digest(lasting);
}

std::string CorpusConfig::recipe_identity() const {
    json::DumpOptions sorted;
    sorted.sort_keys = true;
    return sha256_hex(json::dump(object({{"schema", "ghimera.corpus/1"}, {"model_id", encoder.model_id}, {"revision", encoder.revision},
                                         {"dimensions", encoder.dimensions}, {"text_prefix", encoder.text_prefix},
                                         {"chunk_chars", chunk_chars}, {"overlap_chars", overlap_chars}}), sorted));
}

Original read_original(const Value& document) {
    in_order(document, "the page", {"url", "sha256", "raw", "extracted", "verdict", "transport", "rendered", "source_session", "source_refresh?",
                                    "challenge_use?", "local_input?", "human_browser?", "images?", "duplicate_urls", "occurrences"});
    const auto& extracted = member(document, "extracted");
    in_order(extracted, "extracted", {"title", "text", "language", "links", "byline", "date", "canonical_url", "extraction", "document_parse",
                                      "document_layout", "pdf_transcription?", "source_feed?", "references", "native_rows?", "media_positions?", "comments?"});
    Original o;
    o.record = document;
    o.url = words(document, "url");
    o.sha256 = words(document, "sha256");
    for (const char* field : {"native_rows", "media_positions"})
        if (const auto* rows = held(extracted, field)) {
            if (!rows->is_array() || !held(extracted, "extraction")) not_a_page("invalid page relationships");
            for (const auto& row : rows->as_array())
                if (words(row, "source_sha256") != o.sha256) not_a_page("mismatched row source");
        }
    if (const auto* comments = held(extracted, "comments")) {
        if (!comments->is_array() || comments->size() > 500 || !held(extracted, "extraction"))
            not_a_page("invalid inline comments");
        std::set<std::string> ids;
        for (const auto& row : comments->as_array()) {
            in_order(row, "inline comment", {"item_id", "text", "source_sha256", "parent_id?"});
            if (!ids.insert(words(row, "item_id")).second || words(row, "source_sha256") != o.sha256)
                not_a_page("duplicate comment or mismatched comment source");
            words(row, "text");
            if (row.has("parent_id")) words(row, "parent_id");
        }
    }
    o.title = words(extracted, "title");
    o.text = words(extracted, "text");
    words(extracted, "language");
    const auto& verdict = member(document, "verdict");
    if (words(verdict, "decision") != "accept") throw CorpusError("only accepted pages are kept in the store: " + o.url);
    o.language = words(verdict, "language", true);
    const auto raw = from_base64(words(document, "raw", true));
    if (sha256_hex(raw) != o.sha256) not_a_page("its digest is not that of its bytes");
    if (starts_with(o.url, "urn:ghimera:local:") && !held(document, "local_input")) not_a_page("a local file has no record of its import");
    const auto bind = [&](const Value* evidence, const char* text_key) {
        if (!evidence) return;
        if (words(*evidence, "source_sha256") != o.sha256 || words(*evidence, "source_url") != o.url ||
            (text_key && words(*evidence, text_key) != sha256_hex(o.text))) not_a_page("the record of how it was read is about another page");
    };
    bind(held(extracted, "extraction"), "text_sha256");
    bind(held(extracted, "document_parse"), "text_sha256");
    bind(held(extracted, "pdf_transcription"), nullptr);
    if (held(extracted, "pdf_transcription") && !starts_with(raw, "%PDF-")) not_a_page("a reviewed PDF reading belongs to a PDF");
    if (const auto* images = document.find("images")) {
        if (!images->is_array()) not_a_page("images is not a list");
        std::set<std::string> seen;
        for (const auto& image : images->as_array()) {
            const auto& sha = words(image, "sha256");
            const auto& candidate = member(image, "candidate");
            const auto* interpretation = held(image, "interpretation");
            if (!seen.insert(sha).second || sha256_hex(from_base64(words(image, "raw", true))) != sha || words(member(image, "ocr"), "image_sha256") != sha ||
                words(candidate, "parent_url") != o.url || words(candidate, "parent_sha256") != o.sha256 ||
                (interpretation && (words(*interpretation, "image_sha256") != sha || !member(*interpretation, "relevant").as_bool())))
                not_a_page("a picture is not the one its records describe");
        }
    }
    o.bytes = record_json(document);
    o.id = sha256_hex(o.bytes);
    readings(o);
    return o;
}

std::vector<Passage> document_passages(const Original& document, const CorpusConfig& config) {
    std::vector<Passage> out;
    for (const auto& reading : readings(document))
        for (size_t from = 0; from < reading.chars.size(); from += static_cast<size_t>(config.chunk_chars - config.overlap_chars)) {
            auto passage = cut(document, reading, from, std::min(reading.chars.size(), from + static_cast<size_t>(config.chunk_chars)));
            if (py_strip(passage.text).empty()) continue;
            if (static_cast<long long>(out.size()) == config.max_chunks) throw CorpusError("one page has more passages than max_chunks: " + document.url);
            out.push_back(std::move(passage));
        }
    return out;
}

void check_passage(const Value& passage, const Original& document) {
    const auto from = passage.integer("start", -1), to = passage.integer("end", -1);
    const auto* image = passage.find("image_sha256");
    const auto* claim = passage.find("claim_index");
    if (image && claim && from >= 0 && to > from)
        for (const auto& reading : readings(document)) {
            if (reading.kind != passage.str("kind") || !(reading.image == *image) || !(reading.claim == *claim) || static_cast<size_t>(to) > reading.chars.size()) continue;
            if (record_json(cut(document, reading, static_cast<size_t>(from), static_cast<size_t>(to)).record) == record_json(passage)) return;
        }
    throw CorpusError("the passage does not stand in the page it names");
}

}  // namespace ghn::corpus
