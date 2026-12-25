// The pictures of a page or a PDF that matter to a question ([visuals], ghimera.visual/1): chosen by what
// the page says of them, decoded, read, and then either stated by region by one vision model and checked
// by a second, or judged by their words alone. What fails costs that picture only
// (port of ghimera.visual_stage, visual_model, image_ocr and pdf_figures).
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "documents.hpp"
#include "evidence.hpp"
#include "fetch.hpp"
#include "run_steps.hpp"
#include "vision.hpp"

namespace ghn::ai {

// Parts of a PDF to cut out, by the captions its layout ties to them.
struct FigureChoice {
    struct Figure {
        long long index = 0, page = 0;  // place among the layout's pictures; page from 0
        json::Value region;             // shares of the page
        std::string caption;
    };
    std::vector<Figure> figures;
    std::vector<std::string> omissions;
};
FigureChoice choose_figures(const std::string& layout, const json::Value& rules);  // DoclingDocument JSON, [visuals.pdf_figures]

class PictureStage {
public:
    PictureStage(const json::Value& raw, docs::Documents& documents, ServiceWire& wire, std::function<bool()> cancelled = {});

    const json::Value& config() const { return config_; }
    std::vector<const ServicePolicy*> services() const;

    struct Ports {
        std::string intent;
        std::function<bool(const std::string& url)> permits;                         // whether a picture may be asked for there
        std::function<Response(const std::string& url, long long max_bytes)> fetch;  // throws AiError
        std::function<PageReading(const KeptPage& words)> judge;                     // used when no vision model is set
        StepLog& log;
        RunSpend& spend;
        ModelLog* models = nullptr;
    };
    // ghimera.image-evidence/1 for each picture kept. `encoding` is how the page's bytes read as text.
    std::vector<json::Value> pictures(const KeptPage& page, const std::string& encoding, const Ports& ports);
    std::vector<json::Value> figures(const KeptPage& page, const json::Value& document_layout, const Ports& ports);

private:
    std::optional<json::Value> inspect(const json::Value& candidate, const std::string& bytes, const std::string& final_url, const std::string& type, const std::string& language, const Ports& ports);
    std::optional<json::Value> interpret(const std::string& bytes, const json::Value& ocr, const std::string& url, const Ports& ports);
    json::Value config_;
    docs::Documents& documents_;
    std::optional<PictureModel> vision_, reviewer_;
    std::function<bool()> cancelled_;
};

}  // namespace ghn::ai
