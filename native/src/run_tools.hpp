// What a recipe has a question's run read with: the sealed browser of [browser], the person's own of [human_browser],
// the store of [source_refresh], and the reader of PDF and Word files with [document_extraction]'s limits.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "attended.hpp"
#include "question_documents.hpp"
#include "sealed_browser.hpp"
#include "source_versions.hpp"

namespace ghn::ai {

// The settings of the reader: the machine's own (--documents FILE) with the recipe's limits over them.
json::Value document_settings(const json::Value& machine, const json::Value& recipe);

struct RunTools {
    struct Given {
        std::string documents;                     // --documents FILE, or none
        json::Value assistance{}, local_documents{};   // [human_assistance], and the run's own files, or null
        std::function<double()> now;
        AttendedBrowser::Connect connect;          // what tests put in place of the person's browser
    };
    // Throws SpecError, or what else says that the recipe cannot be had here.
    RunTools(const json::Value& recipe, const Given& given, ServiceWire& wire, const std::function<bool()>& cancelled);

    // `settings`: from page_settings; gets what these tools add.
    void give(RunnerOptions& options, RunnerPages::Settings& settings) const;

    std::unique_ptr<SealedBrowser> browser;
    std::unique_ptr<AttendedBrowser> attended;
    std::unique_ptr<SourceVersions> versions;
    std::unique_ptr<docs::Documents> documents;
    std::optional<DocumentRules> rules;
    std::optional<QuestionDocuments> files;
};

}  // namespace ghn::ai
