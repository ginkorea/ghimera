// Reading a scanned PDF with models ([pdf_transcription], ghimera.pdf-transcription/1): every page is
// drawn, one model writes out its lines and another checks each line against the picture. A single line
// in doubt, or a part left out, refuses the whole document; the ordinary reading is kept beside it
// (port of ghimera.page_transcriber and ghimera.pdf_transcription).
#pragma once
#include <optional>
#include <string>

#include "documents.hpp"
#include "evidence.hpp"
#include "run_steps.hpp"
#include "vision.hpp"

namespace ghn::ai {

// The settings under which this program draws pages itself. worker_python and work_directory of the
// same table are the Python version's and are not used.
inline constexpr const char* kOwnRenderer = "ghimera-native/1";
void check_renderer(const json::Value& renderer, const std::string& where);

class PageTranscriber {
public:
    PageTranscriber(const json::Value& raw, docs::Documents& documents, ServiceWire& wire, std::function<bool()> cancelled = {});

    bool always() const { return config_.str("mode") == "always"; }
    const json::Value& config() const { return config_; }
    std::vector<const ServicePolicy*> services() const { return {&transcriber_.service().http, &reviewer_.service().http}; }

    struct Result {
        std::string text, title, language;
        std::vector<KeptPage::ScannedPage> pages;  // where each page's text stands
        json::Value evidence;                      // ghimera.pdf-transcription-evidence/1
    };
    // `ordinary` is the PDF's own reading as an Extracted record, or null when it was refused. Throws AiError.
    Result read(const std::string& pdf, const std::string& url, const json::Value& ordinary, StepLog& log, RunSpend& spend, ModelLog* models = nullptr);

private:
    json::Value transcribe(const json::Value& page, const std::string& png, const std::string& url, StepLog& log, RunSpend& spend, ModelLog* models);
    json::Value config_;
    docs::Documents& documents_;
    PictureModel transcriber_, reviewer_;
    std::function<bool()> cancelled_;
};

}  // namespace ghn::ai
