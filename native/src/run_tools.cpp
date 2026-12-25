#include "run_tools.hpp"

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "strict.hpp"
#include "util.hpp"

namespace ghn::ai {

using strict::refuse;

namespace {

const json::Value* table(const json::Value& recipe, const char* name) {
    const auto* one = recipe.find(name);
    return one && !one->is_null() ? one : nullptr;
}

DocumentRules document_rules(const json::Value& raw) {
    const auto policy = record::read("DocumentExtractionConfig", raw);
    if ((policy.str("schema") == "chimera.document-extraction/2") != record::given(policy, "media")) refuse("document_extraction.media", "goes with chimera.document-extraction/2, and that form with it");
    if (policy.str("pdf_pipeline") != "native" || policy.find("do_ocr")->as_bool() || policy.find("do_table_structure")->as_bool())
        refuse("document_extraction.pdf_pipeline", "is \"native\", without do_ocr and do_table_structure: the layout, table and OCR models of \"standard\" run in the Python worker. Scanned pages are read with [pdf_transcription]");
    LanguageRules languages;
    languages.languages = texts_of(*policy.find("languages"));
    const auto& known = known_languages();
    for (const auto& code : languages.languages)
        if (std::find(known.begin(), known.end(), code) == known.end() || std::count(languages.languages.begin(), languages.languages.end(), code) > 1)
            refuse("document_extraction.languages", "names each candidate once, out of " + join(known, " "));
    if (policy.integer("language_min_chars") > policy.integer("language_max_chars")) refuse("document_extraction.language_min_chars", "is at most language_max_chars");
    languages.min_chars = static_cast<int>(std::min<int64_t>(1'000'000, policy.integer("language_min_chars")));
    languages.max_chars = static_cast<int>(std::min<int64_t>(1'000'000, policy.integer("language_max_chars")));
    languages.min_confidence = policy.find("language_min_confidence")->as_number();
    languages.min_margin = policy.find("language_min_margin")->as_number();
    return {std::move(languages), record::digest(policy)};
}

}  // namespace

json::Value document_settings(const json::Value& machine, const json::Value& recipe) {
    auto out = machine;
    // Text in a page's pictures is the business of [pdf_transcription] and [visuals], as in the recipe's own words.
    out.erase("ocr");
    out.erase("media");
    for (const char* key : {"max_input_bytes", "max_output_bytes", "max_text_chars", "max_links", "max_workers", "timeout_seconds", "max_pages", "max_archive_entries", "max_expanded_bytes", "max_compression_ratio", "cpu_threads", "media"})
        if (record::given(recipe, key)) out.set(key, *recipe.find(key));
    return out;
}

RunTools::RunTools(const json::Value& recipe, const Given& given, ServiceWire& wire, const std::function<bool()>& cancelled) {
    if (const auto* raw = table(recipe, "browser")) browser = std::make_unique<SealedBrowser>(*raw);
    const bool help = !given.assistance.is_null();
    if (const auto* raw = table(recipe, "human_browser")) {
        const auto* reasons = raw->is_object() ? raw->find("assistance_reasons") : nullptr;
        if (help && reasons && reasons->is_array() && !reasons->size()) refuse("human_assistance", "is for human_browser.assistance_reasons, which names none");
        attended = std::make_unique<AttendedBrowser>(*raw, help ? open_assistant(given.assistance) : nullptr, given.connect);
    } else if (help) refuse("human_assistance", "needs [human_browser] in the recipe");
    if (const auto* raw = table(recipe, "source_refresh")) versions = std::make_unique<SourceVersions>(*raw, given.now);
    const auto* extraction = table(recipe, "document_extraction");
    if (extraction) rules = document_rules(*extraction);
    if (!given.documents.empty()) {
        const auto machine = toml_to_json(read_file(given.documents));
        documents = std::make_unique<docs::Documents>(extraction ? document_settings(machine, record::read("DocumentExtractionConfig", *extraction)) : machine);
    }
    files.emplace(documents.get(), recipe, given.local_documents, wire, cancelled);
    if (rules) files->read_with(*rules);
}

void RunTools::give(RunnerOptions& options, RunnerPages::Settings& settings) const {
    options.browser = browser.get();
    options.attended = attended.get();
    options.documents = documents.get();
    settings.versions = versions.get();
    if (documents) settings.documents = rules;
}

}  // namespace ghn::ai
