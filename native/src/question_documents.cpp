#include "question_documents.hpp"

#include <algorithm>

#include "page_record.hpp"
#include "record_json.hpp"
#include "refusals.hpp"
#include "strict.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn::ai {
namespace {

const json::Value* table(const json::Value& recipe, const char* name, const docs::Documents* documents) {
    const auto* one = documents ? recipe.find(name) : nullptr;
    return one && !one->is_null() ? one : nullptr;
}

bool pdf(const KeptPage& page) { return starts_with(page.raw, "%PDF-"); }

}  // namespace

QuestionDocuments::QuestionDocuments(docs::Documents* documents, const json::Value& recipe, const json::Value& named, ServiceWire& wire, std::function<bool()> cancelled)
    : documents_(documents), cancelled_(std::move(cancelled)) {
    if (const auto* raw = table(recipe, "pdf_transcription", documents)) transcriber_.emplace(*raw, *documents, wire, cancelled_);
    if (const auto* raw = table(recipe, "visuals", documents)) pictures_.emplace(*raw, *documents, wire, cancelled_);
    if (const auto* raw = table(recipe, "local_inputs", documents)) {
        inputs_.emplace(*raw);
        if (raw->integer("max_input_bytes") > documents->settings().max_input_bytes) strict::refuse("local_inputs.max_input_bytes", "is at most max_input_bytes of the --documents file");
    }
    long long looks = 1;
    if (const auto* execution = recipe.find("execution"); execution && execution->is_object()) looks = execution->integer("visual_workers", 1);
    looking_ = std::make_unique<std::counting_semaphore<>>(looks);
    if (named.is_null()) return;
    if (!documents) strict::refuse("local_documents", "needs --documents FILE, which names the libraries that read them");
    if (!inputs_) strict::refuse("local_inputs", "is needed for the run's own files: it says which folders may be read");
    for (auto& one : read_local_documents(named, "local_documents")) {
        if (!inputs_->permits(one.path)) strict::refuse("local_documents", "names a file outside local_inputs.allowed_roots: " + one.path);
        const auto address = one.address();
        local_.emplace(address, std::move(one));
    }
}

std::vector<std::string> QuestionDocuments::local_addresses() const {
    std::vector<std::string> out;
    for (const auto& [address, _] : local_) out.push_back(address);
    return out;
}

std::vector<const ServicePolicy*> QuestionDocuments::services() const {
    std::vector<const ServicePolicy*> out;
    if (transcriber_) out = transcriber_->services();
    if (pictures_) for (const auto* one : pictures_->services()) out.push_back(one);
    return out;
}

void QuestionDocuments::check(const CollectRules& rules, const std::optional<ScoringRules>& scoring) const {
    if (transcriber_ && (rules.judgment || (scoring && scoring->log_vectors))) strict::refuse("pdf_transcription", "does not go with document_judgment or scoring.run_encoding_recovery, which are bound to a page's own text");
}

KeptPage QuestionDocuments::fetch(const std::string& url, const Scope& scope, StepLog& log, RunSpend& spend) {
    log_ = &log;
    spend_ = &spend;
    const auto found = local_.find(url);
    if (found == local_.end()) return pages_->fetch(url, scope, log, spend);
    const auto began = now_seconds();
    LocalInputs::Snapshot snapshot;
    std::string code, detail;
    try { snapshot = inputs_->read(found->second); }
    catch (const GhimeraRefused& e) { code = e.code(); detail = e.detail(); }
    auto row = step("local_input", code.empty() ? "owned_local_snapshot" : "local_input_refused", {{"url", url}, {"bytes_read", snapshot.bytes.size()}, {"latency_seconds", std::max(0.0, now_seconds() - began)}});
    if (code.empty()) row.set("local_input", snapshot.evidence);
    else { row.set("refusal", code); row.set("detail", detail); }
    log.append(std::move(row));
    ++spend.local_inputs;
    spend.local_input_bytes += static_cast<long long>(snapshot.bytes.size());
    spend.bytes_read += static_cast<long long>(snapshot.bytes.size());
    if (!code.empty()) throw PageRefused(code, detail);
    KeptPage page;
    page.url = url;
    page.sha256 = found->second.sha256;
    page.raw = std::move(snapshot.bytes);
    page.about.set("local_input", snapshot.evidence);
    page.response = fields({{"status", 200}, {"content_type", found->second.content_type}});
    return page;
}

void QuestionDocuments::read_document(KeptPage& page) {
    try { take_document(page, documents_->read({page.url, local_.at(page.url).content_type, page.raw}, cancelled_), "und", rules_ ? &*rules_ : nullptr); }
    catch (const docs::DocumentError& e) { throw PageRefused("extraction_failed", e.what()); }
}

void QuestionDocuments::read(KeptPage& page) {
    json::Value ordinary;
    try {
        if (owns(page.url)) read_document(page);
        else pages_->read(page);
        if (!transcriber_ || !pdf(page) || !transcriber_->always()) return;
        ordinary = extracted_record(page);
    } catch (const PageRefused& e) {
        if (!transcriber_ || !pdf(page) || e.code != "extraction_failed") throw;
    }
    try {
        const auto read = transcriber_->read(page.raw, page.url, ordinary, *log_, *spend_, models_);
        page.title = read.title;
        page.text = read.text;
        page.language = read.language;
        page.parse = {};
        page.links.clear();
        page.about.set("extracted", fields({{"pdf_transcription", read.evidence}}));
        take_about(page);
    } catch (const AiError& e) {
        // What the models could not read costs this page, and its bytes are kept like those of any page without text.
        if (e.code == "adapter_contract" || e.code == "ledger_sink_failed") throw;
        throw PageRefused(e.code, e.what());
    }
}

void QuestionDocuments::look(KeptPage& page, const Question& question, const Scope& scope, AiRole& judge, StepLog& log, RunSpend& spend, ModelLog* models) {
    if (!pictures_ || (owns(page.url) && !pdf(page))) return;
    Scope wider = scope;
    wider.max_depth = 0;
    wider.content_types.clear();
    const auto& config = pictures_->config();
    for (const auto& one : config.find("image_types")->as_array()) wider.content_types.push_back(one.as_string());
    for (const auto& one : config.find("allowed_hosts")->as_array())
        if (std::find(wider.allowed_hosts.begin(), wider.allowed_hosts.end(), one.as_string()) == wider.allowed_hosts.end()) wider.allowed_hosts.push_back(one.as_string());
    const PictureStage::Ports ports{
        question.text, [&](const std::string& url) { return wider.permits(url); },
        [&](const std::string& url, long long most) { return pages_->picture(url, wider, most, log, spend); },
        [&](const KeptPage& words) {
            const auto ask = [&] { return judge.judge(question.text, words, false, json::Value::array()); };
            ++spend.judge_calls;
            if (!models) return ask();
            const auto request = port_input({question.json(), extracted_record(words)}, fields({{"second_look", false}}));
            return PageReading::from(models->record({.phase = "verdict", .model = judge.service().identity(), .request = request, .url = words.url}, [&] { return ask().json(); }));
        },
        log, spend, models};
    looking_->acquire();
    const std::shared_ptr<void> done(nullptr, [this](void*) { looking_->release(); });
    const auto* extracted = page.about.find("extracted");
    const auto* layout = extracted ? extracted->find("document_layout") : nullptr;
    const auto found = pdf(page) ? pictures_->figures(page, layout ? *layout : json::Value(), ports)
                                 : page.parsed_as == "extraction" ? pictures_->pictures(page, page.parse.str("encoding"), ports) : std::vector<json::Value>{};
    if (!found.empty()) page.about.set("images", json::Array(found.begin(), found.end()));
    take_about(page);
}

}  // namespace ghn::ai
