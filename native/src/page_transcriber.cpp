#include "page_transcriber.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <thread>

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "refusals.hpp"
#include "strict.hpp"

namespace ghn::ai {
namespace {

json::Value read_config(const json::Value& raw) {
    json::Value c;
    try { c = record::read("PdfTranscriptionConfig", raw); }
    catch (const record::RecordError& e) { throw SpecError("pdf_transcription: " + std::string(e.what())); }
    const auto& pages = *c.find("pages");
    check_renderer(*pages.find("renderer"), "pdf_transcription.pages.renderer");
    const auto& languages = pages.find("languages")->as_array();
    std::set<std::string> seen;
    for (const auto& one : languages)
        if (py_strip(one.as_string()).empty() || !seen.insert(one.as_string()).second) strict::refuse("pdf_transcription.pages.languages", "names each language once, none blank");
    if (!seen.contains(c.str("language_hint"))) strict::refuse("pdf_transcription.language_hint", "is one of pages.languages");
    const auto &first = *pages.find("transcriber"), &second = *pages.find("reviewer");
    for (const auto* one : {&first, &second}) if (one->str("response_format") != "json_object") strict::refuse("pdf_transcription.pages", "needs models with response_format = \"json_object\"");
    if (first.str("model_id") == second.str("model_id") && first.str("revision") == second.str("revision")) strict::refuse("pdf_transcription.pages.reviewer", "is another model than the transcriber");
    return c;
}

json::Value shaped(const char* shape, const std::string& text) {
    try { return record::parse(shape, text); }
    catch (const record::RecordError& e) { throw AiError("adapter_contract", std::string("the model's reply has the wrong shape: ") + e.what()); }
}

std::string lines_text(const json::Value& proposal) {
    std::vector<std::string> lines;
    for (const auto& line : proposal.find("lines")->as_array()) lines.push_back(line.as_string());
    return join(lines, "\n");
}

}  // namespace

void check_renderer(const json::Value& renderer, const std::string& where) {
    for (const auto* key : {"renderer_package_version", "image_package_version"})
        if (renderer.str(key) != kOwnRenderer)
            strict::refuse(where + "." + key, "is \"" + std::string(kOwnRenderer) + "\" where this program draws the pages; pages drawn by pypdfium2 need the Python worker");
    if (renderer.integer("max_image_bytes") > renderer.integer("max_total_image_bytes")) strict::refuse(where, "allows one picture more than all of them together");
}

PageTranscriber::PageTranscriber(const json::Value& raw, docs::Documents& documents, ServiceWire& wire, std::function<bool()> cancelled)
    : config_(read_config(raw)), documents_(documents),
      transcriber_(read_model_service(*raw.find("pages")->find("transcriber"), "pdf_transcription.pages.transcriber"), wire, false, cancelled),
      reviewer_(read_model_service(*raw.find("pages")->find("reviewer"), "pdf_transcription.pages.reviewer"), wire, false, cancelled), cancelled_(std::move(cancelled)) {
    if (!documents_.reads_pdf()) strict::refuse("pdf_transcription", "needs pdfium_library in the --documents file");
}

json::Value PageTranscriber::transcribe(const json::Value& page, const std::string& png, const std::string& url, StepLog& log, RunSpend& spend, ModelLog* models) {
    const auto& rules = *config_.find("pages");
    const auto image = page.str("image_sha256");
    const auto most_doubts = static_cast<size_t>(rules.integer("max_uncertain_regions"));
    json::Array calls;
    const auto ask = [&](const PictureModel& model, const char* role, const std::string& prompt) {
        PictureModel::Call call;
        const auto keep = [&] {
            if (call.request_sha256.empty()) return;
            calls.push_back(record::read("PageTranscriptionCall", fields({{"role", role}, {"service", model.service().record}, {"image_sha256", image}, {"request_sha256", call.request_sha256},
                {"response_sha256", call.response_sha256.empty() ? json::Value() : json::Value(call.response_sha256)}, {"response_bytes", call.response_bytes}, {"usage", call.usage}, {"outcome", call.outcome}, {"finish_reason", call.finish_reason}})));
            log.append(step("transcription", std::string("page_") + role + "_completed", {{"url", url}, {"transcription_call", calls.back()}}));
        };
        try {
            model.ask(prompt, "image/png", png, call, [&](const std::string& request) {
                ++spend.judge_calls;
                log.append(step("transcription_model", std::string("page_") + role + "_attempt:" + image + ":" + request, {{"url", url}}));
            }, {models, "transcription_model", url});
        } catch (...) {
            keep();
            throw;
        }
        keep();
        return call.content;
    };
    const auto wrong = [](const char* why) { return AiError("adapter_contract", std::string("a page's transcription does not fit the page: ") + why); };

    const auto proposal = shaped("PageTranscriptionProposal", ask(transcriber_, "transcription", vision_text("transcribe") +
        python_json(fields({{"image_sha256", image}, {"language_hint", config_.str("language_hint")}, {"max_lines", *rules.find("max_lines")}, {"max_text_chars", *rules.find("max_text_chars")}, {"max_uncertain_regions", *rules.find("max_uncertain_regions")}}))));
    const auto count = proposal.find("lines")->size();
    if (proposal.str("image_sha256") != image) throw wrong("another picture");
    if (static_cast<long long>(count) > rules.integer("max_lines") || static_cast<long long>(py_len(lines_text(proposal))) > rules.integer("max_text_chars") || proposal.find("uncertain_regions")->size() > most_doubts)
        throw wrong("over max_lines, max_text_chars or max_uncertain_regions");
    const auto digest = record::digest(proposal);
    const auto review = shaped("PageTranscriptionReview", ask(reviewer_, "review", vision_text("transcribe_review") +
        python_json(fields({{"image_sha256", image}, {"proposal_sha256", digest}, {"proposal", proposal}, {"max_omitted_regions", *rules.find("max_uncertain_regions")}}))));
    std::set<long long> judged;
    size_t named = 0;
    for (const auto* list : {"accepted_line_indices", "uncertain_line_indices"})
        for (const auto& at : review.find(list)->as_array()) { judged.insert(at.as_int()); ++named; }
    if (review.str("image_sha256") != image || review.str("proposal_sha256") != digest || review.find("omitted_regions")->size() > most_doubts) throw wrong("the check is of something else");
    if (named != count || judged.size() != count || (count && *judged.rbegin() != static_cast<long long>(count) - 1)) throw wrong("the check does not name every line once");
    return record::read("ReviewedPageTranscription", fields({{"schema", "ghimera.reviewed-page-transcription/1"}, {"page", page}, {"config", rules}, {"policy_sha256", record::digest(rules)},
                                                             {"language_hint", config_.str("language_hint")}, {"proposal", proposal}, {"review", review}, {"calls", calls}}));
}

PageTranscriber::Result PageTranscriber::read(const std::string& pdf, const std::string& url, const json::Value& ordinary, StepLog& log, RunSpend& spend, ModelLog* models) {
    const auto& renderer = *config_.find("pages")->find("renderer");
    auto chosen = step("policy", "pdf_transcription_selected:" + record::digest(config_), {{"url", url}});
    if (ordinary.is_null()) chosen.set("refusal", "extraction_failed");
    else chosen.set("document_parse", *ordinary.find("document_parse"));
    log.append(std::move(chosen));
    if (!pdf.starts_with("%PDF-") || static_cast<long long>(pdf.size()) > renderer.integer("max_input_bytes")) throw AiError("extraction_failed", "the PDF is over pdf_transcription.pages.renderer.max_input_bytes");

    const auto source = sha256_hex(pdf), policy = record::digest(renderer);
    std::vector<std::pair<json::Value, std::string>> pages;  // the record of the picture, and the picture
    long long bytes = 0;
    try {
        for (long long count = 1; static_cast<long long>(pages.size()) < count;) {
            const auto drawn = documents_.ask("draw_pages", fields({{"body_b64", base64_encode(pdf)}, {"first", pages.size()}, {"limits", renderer}}), cancelled_, renderer.find("timeout_seconds")->as_number());
            count = drawn.integer("page_count");
            for (const auto& one : drawn.find("pages")->as_array()) {
                auto png = record::unpack_standard(one.str("png"));
                if ((bytes += static_cast<long long>(png.size())) > renderer.integer("max_total_image_bytes")) throw docs::DocumentError("the pages drawn are over max_total_image_bytes");
                pages.emplace_back(record::read("RenderedPdfPage", fields({{"schema", "ghimera.rendered-pdf-page/1"}, {"source_sha256", source}, {"policy_sha256", policy}, {"page_index", pages.size()}, {"page_count", count},
                                       {"width", *one.find("width")}, {"height", *one.find("height")}, {"scale", *renderer.find("scale")}, {"image_sha256", sha256_hex(png)}, {"png", record::pack(png)}})), std::move(png));
            }
        }
    } catch (const docs::DocumentError& e) {
        throw AiError("extraction_failed", e.what());
    }

    json::Array read(pages.size());
    std::vector<std::exception_ptr> failures(pages.size());
    std::atomic<size_t> next{0};
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    const auto side_by_side = std::min(pages.size(), static_cast<size_t>(config_.find("pages")->integer("max_concurrent_pages")));
    for (size_t i = 0; i < side_by_side; ++i)
        readers.emplace_back([&] {
            for (size_t at; !stop && (at = next++) < pages.size();) {
                try { read[at] = transcribe(pages[at].first, pages[at].second, url, log, spend, models); }
                catch (...) { failures[at] = std::current_exception(); stop = true; }
            }
        });
    for (auto& reader : readers) reader.join();
    for (const auto& failure : failures) if (failure) std::rethrow_exception(failure);

    Result out;
    std::vector<std::string> texts;
    size_t start = 0;
    for (size_t i = 0; i < read.size(); ++i) {
        const auto &proposal = *read[i].find("proposal"), &review = *read[i].find("review");
        if (!proposal.find("lines")->size() || proposal.find("uncertain_regions")->size() || review.find("uncertain_line_indices")->size() || review.find("omitted_regions")->size())
            throw AiError("extraction_failed", "page " + std::to_string(i + 1) + " was not read for sure: the models left lines or parts of it in doubt, so the document is refused whole");
        texts.push_back(lines_text(proposal));
        out.pages.push_back({static_cast<int>(i), start, start + py_len(texts.back())});
        start = out.pages.back().end + 2;
    }
    out.text = join(texts, "\n\n");
    const long long chars = static_cast<long long>(py_len(out.text)), most = config_.integer("max_document_text_chars");
    if (chars > most) throw AiError("bound_exceeded", bound_detail("pdf_transcription.max_document_text_chars", static_cast<double>(chars), static_cast<double>(most)));
    out.language = config_.str("language_hint");
    out.title = ordinary.is_null() ? read[0].find("proposal")->find("lines")->as_array()[0].as_string() : ordinary.str("title");
    out.evidence = record::read("PdfTranscriptionEvidence", fields({{"schema", "ghimera.pdf-transcription-evidence/1"}, {"source_url", url}, {"source_sha256", source}, {"config", config_}, {"pages", read},
                                                                    {"native_reading", ordinary}, {"native_refusal", ordinary.is_null() ? json::Value("extraction_failed") : json::Value()}}));
    return out;
}

}  // namespace ghn::ai
