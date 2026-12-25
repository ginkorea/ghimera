#include "evidence.hpp"

#include <algorithm>
#include <map>
#include <set>

#include "record_json.hpp"
#include "rx.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

constexpr size_t kMostLeads = 8, kMostNames = 16;

const std::vector<std::string> kGrades{"direct", "supporting", "background", "unjudged", "unrelated"};

std::string text_or(const json::Value& v, const char* key) { return v.str(key); }

// The words of a question, once each. Letters, digits and _ only, as Python's \w has them.
std::vector<std::string> words_of(const std::string& intent) {
    static const Regex word(R"([\p{L}\p{N}_]+)");
    std::vector<std::string> out;
    for (const auto& hit : word.finditer(intent))
        if (std::find(out.begin(), out.end(), hit.group(0)) == out.end()) out.push_back(hit.group(0));
    return out;
}

long long hits(const std::vector<Regex>& terms, const std::string& text) {
    return std::count_if(terms.begin(), terms.end(), [&](const auto& term) { return term.search(text).has_value(); });
}

long long length(const json::Value& citation) { return citation.integer("end") - citation.integer("start"); }

}  // namespace

std::string PageReading::grade() const {
    if (!relevance.empty()) return relevance;
    return decision == "reject" ? "unrelated" : decision == "accept" ? "supporting" : "background";
}

int PageReading::answer_rank() const {
    const auto at = std::find(kGrades.begin(), kGrades.end(), grade()) - kGrades.begin();
    return at == 4 ? -1 : static_cast<int>(at);
}

json::Value PageReading::json() const {
    auto out = fields({{"model_call", call}, {"decision", decision}, {"kind", kind}, {"publisher", publisher},
                       {"language", language}, {"reason", reason}, {"date", date ? json::Value(*date) : json::Value()}});
    if (!relevance.empty()) out.set("relevance", relevance);
    if (!subject.empty()) out.set("subject", subject);
    if (!informs.empty()) out.set("informs", strings(informs));
    if (!contribution.empty()) out.set("contribution", contribution);
    if (!follow.empty()) {
        auto list = json::Value::array();
        for (const auto& lead : follow) {
            auto one = fields({{"kind", lead.kind}, {"value", lead.value}});
            if (lead.why) one.set("why", *lead.why);
            list.push(one);
        }
        out.set("follow", list);
    }
    if (!names.empty()) {
        auto list = json::Value::array();
        for (const auto& name : names) list.push(fields({{"kind", name.kind}, {"text", name.text}}));
        out.set("names", list);
    }
    return out;
}

PageReading PageReading::from(const json::Value& reply) {
    PageReading r;
    r.decision = text_or(reply, "decision");
    r.kind = text_or(reply, "kind");
    r.publisher = text_or(reply, "publisher");
    r.language = text_or(reply, "language");
    r.reason = text_or(reply, "reason");
    if (const auto* date = reply.find("date"); date && date->is_string()) r.date = date->as_string();
    r.relevance = text_or(reply, "relevance");
    r.subject = text_or(reply, "subject");
    r.contribution = text_or(reply, "contribution");
    const auto each = [&](const char* key, size_t most, auto&& take) {
        if (const auto* list = reply.find(key); list && list->is_array())
            for (size_t i = 0; i < std::min(list->size(), most); ++i) take(list->as_array()[i]);
    };
    each("informs", SIZE_MAX, [&](const auto& one) { r.informs.push_back(one.as_string()); });
    each("follow", kMostLeads, [&](const auto& one) {
        const auto* why = one.find("why");
        r.follow.push_back({one.str("kind"), one.str("value"), why && why->is_string() ? std::optional(why->as_string()) : std::nullopt});
    });
    each("names", kMostNames, [&](const auto& one) { r.names.push_back({one.str("kind"), one.str("text")}); });
    if (const auto* call = reply.find("model_call")) r.call = *call;
    return r;
}

std::string KeptPage::identity() const {
    auto parts = url + "\n" + sha256 + "\n" + sha256_hex(text);
    for (const auto& image : images) parts += "\n" + content_digest_of(image);
    return sha256_hex(parts);
}

json::Value page_citation(const KeptPage& page, const Chars& text, size_t start, size_t end) {
    auto out = fields({{"document_id", "doc:" + page.sha256}, {"source_url", page.url}, {"document_sha256", page.sha256},
                       {"text_sha256", sha256_hex(page.text)}, {"start", start}, {"end", end}, {"quote", text.slice(start, end)}});
    if (page.scanned.empty()) return out;
    out.set("basis", "reviewed_pdf_transcription");
    auto cited = json::Value::array();
    for (const auto& one : page.scanned)
        if (start < one.end && end > one.start) cited.push(one.index);
    if (cited.size()) out.set("page_indices", cited);
    return out;
}

json::Value image_citation(const KeptPage& page, const json::Value& image, size_t span) {
    const auto& one = image.find("spans")->as_array().at(span);
    auto out = fields({{"document_id", "doc:" + page.sha256}, {"source_url", page.url}, {"document_sha256", page.sha256},
                       {"text_sha256", sha256_hex(image.str("text"))}, {"start", *one.find("start")}, {"end", *one.find("end")},
                       {"quote", *one.find("quote")}, {"basis", *one.find("basis")}});
    if (const auto* pdf_page = image.find("pdf_page_index")) out.set("page_indices", json::Array{*pdf_page});
    out.set("visual_anchor", fields({{"reading_sha256", content_digest_of(image)}, {"image_sha256", *image.find("image_sha256")},
                                     {"span_index", span}, {"regions", *one.find("regions")}}));
    return out;
}

std::string citation_id(const json::Value& citation) { return "cite:" + content_digest_of(citation); }

bool visual_citation(const json::Value& citation) {
    const auto basis = citation.str("basis");
    return basis == "image_ocr" || basis == "reviewed_visual_claim";
}

bool citation_matches(const json::Value& citation, const KeptPage& page) {
    if (sha256_hex(page.raw) != page.sha256) return false;
    if (const auto* anchor = citation.find("visual_anchor")) {
        const auto span = anchor->integer("span_index", -1);
        for (const auto& image : page.images)
            if (image.str("image_sha256") == anchor->str("image_sha256"))
                return span >= 0 && static_cast<size_t>(span) < image.find("spans")->size() &&
                       image_citation(page, image, static_cast<size_t>(span)) == citation;
        return false;
    }
    const Chars text(page.text);
    const auto start = citation.integer("start", -1), end = citation.integer("end", -1);
    return start >= 0 && end > start && end <= static_cast<int64_t>(text.size()) &&
           page_citation(page, text, static_cast<size_t>(start), static_cast<size_t>(end)) == citation;
}

json::Value EvidenceContext::json() const {
    auto list = json::Value::array();
    for (const auto& window : windows) list.push(fields({{"citation", window.citation}, {"citation_id", window.id}}));
    return fields({{"windows", list}, {"documents", documents}, {"omitted_documents", omitted_documents}});
}

bool EvidenceContext::visual() const {
    return std::any_of(windows.begin(), windows.end(), [](const auto& window) { return visual_citation(window.citation); });
}

EvidenceContext select_context(const ContextRules& rules, const std::string& intent, const std::vector<const KeptPage*>& pages,
                               const std::vector<json::Value>& required) {
    struct Chosen {
        size_t page;
        std::string reading;  // empty: the page's own text; else the image reading its offsets are in
        long long start, end;
        json::Value citation;
    };
    std::vector<const KeptPage*> originals;
    std::set<std::string> seen;
    for (const auto* page : pages)
        if (seen.insert(page->identity()).second) originals.push_back(page);
    std::vector<Chosen> windows;
    std::vector<size_t> chosen;
    long long used = 0;
    const auto is_chosen = [&](size_t page) { return std::find(chosen.begin(), chosen.end(), page) != chosen.end(); };
    const auto has = [&](size_t page, const std::string& reading, long long start, long long end) {
        return std::any_of(windows.begin(), windows.end(), [&](const auto& w) {
            return w.page == page && w.reading == reading && w.start == start && w.end == end;
        });
    };
    const auto add = [&](size_t page, json::Value citation) {
        const auto* anchor = citation.find("visual_anchor");
        used += length(citation);
        const auto start = citation.integer("start"), end = citation.integer("end");
        windows.push_back({page, anchor ? anchor->str("reading_sha256") : "", start, end, std::move(citation)});
        if (!is_chosen(page)) chosen.push_back(page);
    };
    const auto full = [&] { return static_cast<long long>(chosen.size()) >= rules.max_documents; };

    for (const auto& citation : required) {
        const auto found = std::find_if(originals.begin(), originals.end(), [&](const auto* page) { return citation_matches(citation, *page); });
        if (found == originals.end()) throw AiError("unsupported_answer", "a citation that must be shown is not a span of a kept page");
        const auto page = static_cast<size_t>(found - originals.begin());
        const auto* anchor = citation.find("visual_anchor");
        if (has(page, anchor ? anchor->str("reading_sha256") : "", citation.integer("start"), citation.integer("end"))) continue;
        if (used + length(citation) > rules.max_chars || (!is_chosen(page) && full())) continue;
        add(page, citation);
    }

    std::vector<Regex> terms;
    for (const auto& word : words_of(intent)) terms.emplace_back(word, true);
    auto order = chosen;
    for (size_t i = 0; i < originals.size(); ++i)
        if (!is_chosen(i)) order.push_back(i);
    for (const auto at : order) {
        const auto& page = *originals[at];
        if (!is_chosen(at) && full()) continue;
        const auto count = [&] { return std::count_if(windows.begin(), windows.end(), [&](const auto& w) { return w.page == at; }); };

        struct Visual { long long matched; bool words_only; std::string id; json::Value citation; };
        std::vector<Visual> visuals;
        for (const auto& image : page.images)
            for (size_t span = 0; span < image.find("spans")->size(); ++span) {
                auto citation = image_citation(page, image, span);
                visuals.push_back({hits(terms, citation.str("quote")), citation.str("basis") != "reviewed_visual_claim", citation_id(citation), citation});
            }
        std::stable_sort(visuals.begin(), visuals.end(), [](const auto& a, const auto& b) {
            return std::tie(b.matched, a.words_only, a.id) < std::tie(a.matched, b.words_only, b.id);
        });
        for (auto& one : visuals) {
            if (has(at, one.citation.find("visual_anchor")->str("reading_sha256"), one.citation.integer("start"), one.citation.integer("end"))) continue;
            if (count() >= rules.max_windows_per_document || used + length(one.citation) > rules.max_chars) break;
            add(at, std::move(one.citation));
        }

        const Chars text(page.text);
        const auto size = static_cast<long long>(text.size());
        const long long stride = rules.window_chars - rules.overlap_chars;
        std::set<long long> starts{0};
        for (const auto& term : terms)
            for (const auto& hit : term.finditer(page.text)) starts.insert(static_cast<long long>(text.character(hit.start)) / stride * stride);
        std::vector<std::pair<long long, long long>> ranked;  // most words first, then the earliest
        for (const auto start : starts)
            ranked.emplace_back(-hits(terms, text.slice(static_cast<size_t>(start), static_cast<size_t>(start + rules.window_chars))), start);
        std::sort(ranked.begin(), ranked.end());
        for (const auto& [_, start] : ranked) {
            if (count() >= rules.max_windows_per_document) break;
            const long long room = rules.max_chars - used;
            if (room <= 0) break;
            const long long end = std::min({size, start + rules.window_chars, start + room});
            if (end <= start || std::any_of(windows.begin(), windows.end(), [&](const auto& w) {
                    return w.page == at && w.reading.empty() && start < w.end && end > w.start;
                })) continue;
            add(at, page_citation(page, text, static_cast<size_t>(start), static_cast<size_t>(end)));
        }
    }

    EvidenceContext out;
    for (const auto at : chosen) {
        const auto& page = *originals[at];
        const auto size = static_cast<long long>(py_len(page.text));
        std::vector<std::pair<long long, long long>> spans;
        long long shown = 0, visual_text = 0, visual_quotes = 0;
        for (const auto& w : windows) {
            if (w.page != at) continue;
            if (w.reading.empty()) spans.emplace_back(w.start, w.end);
            else shown += w.end - w.start;
        }
        std::sort(spans.begin(), spans.end());
        long long covered = 0, cursor = 0;
        for (const auto& [start, end] : spans) {
            covered += std::max(0LL, end - std::max(start, cursor));
            cursor = std::max(cursor, end);
        }
        for (const auto& image : page.images) {
            visual_text += static_cast<long long>(py_len(image.str("text")));
            for (const auto& span : image.find("spans")->as_array()) visual_quotes += length(span);
        }
        auto one = fields({{"document_id", "doc:" + page.sha256}, {"url", page.url}, {"title", page.title}, {"language", page.language},
                           {"text_chars", size}, {"selected_chars", covered}, {"omitted_chars", size - covered}});
        if (visual_text) one.set("visual_chars", visual_text);
        if (shown) one.set("selected_visual_chars", shown);
        if (visual_quotes - shown) one.set("omitted_visual_chars", visual_quotes - shown);
        out.documents.push(one);
    }
    for (size_t i = 0; i < originals.size(); ++i)
        if (!is_chosen(i)) out.omitted_documents.push(fields({{"document_id", "doc:" + originals[i]->sha256}, {"reason", "context_limit"}}));
    for (auto& window : windows) {
        auto id = citation_id(window.citation);
        out.windows.push_back({std::move(id), std::move(window.citation)});
    }
    return out;
}

json::Value with_quotes(const json::Value& reply, const EvidenceContext& context) {
    auto out = reply;
    auto* list = out.find("coverage");
    if (!list) list = out.find("claims");
    for (auto& item : list->as_array())
        for (auto& citation : item.find("citations")->as_array()) {
            const auto id = citation.str("citation_id");
            const auto found = std::find_if(context.windows.begin(), context.windows.end(), [&](const auto& window) { return window.id == id; });
            if (found == context.windows.end()) throw AiError("unsupported_answer", "the reply cites a passage that it was not shown");
            citation = found->citation;
        }
    return out;
}

}  // namespace ghn::ai
