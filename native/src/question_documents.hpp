// PDF and Word files, scanned pages and pictures in a run for a question: the recipe's [visuals],
// [pdf_transcription] and [local_inputs], read by the reader of --documents. It stands between the
// run and the pages it asks for, so everything else of a run is as without it.
#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <vector>

#include "local_inputs.hpp"
#include "model_log.hpp"
#include "page_transcriber.hpp"
#include "picture_stage.hpp"
#include "runner_pages.hpp"

namespace ghn::ai {

class QuestionDocuments : public PageSource {
public:
    // Without `documents` those tables are not used, as the command says. `named`: the run's own files, each a table
    // with path, sha256 and content_type, or null. Throws SpecError.
    QuestionDocuments(docs::Documents* documents, const json::Value& recipe, const json::Value& named, ServiceWire& wire, std::function<bool()> cancelled = {});

    void over(RunnerPages& pages) { pages_ = &pages; }  // where every other page comes from
    void read_with(const DocumentRules& rules) { rules_ = rules; }

    std::vector<std::string> local_addresses() const;
    bool looks() const { return pictures_.has_value(); }
    std::vector<const ServicePolicy*> services() const;
    // What only holds together with the rest of the recipe. Throws SpecError.
    void check(const CollectRules& rules, const std::optional<ScoringRules>& scoring) const;

    KeptPage fetch(const std::string& url, const Scope& scope, StepLog& log, RunSpend& spend) override;
    void read(KeptPage& page) override;
    int discovery_depth(const std::string& url) const override {
        return pages_ && !owns(url) ? pages_->discovery_depth(url) : 0;
    }
    bool owns(const std::string& url) const override { return local_.contains(url); }
    // Its pictures that matter to the question, once the page itself is judged. `models` writes the calls down first.
    void look(KeptPage& page, const Question& question, const Scope& scope, AiRole& judge, StepLog& log, RunSpend& spend, ModelLog* models = nullptr);
    void write_calls_to(ModelLog* models) { models_ = models; }  // those of the reading itself

private:
    void read_document(KeptPage& page);
    RunnerPages* pages_ = nullptr;
    docs::Documents* documents_;
    std::optional<DocumentRules> rules_;
    std::optional<PageTranscriber> transcriber_;
    std::optional<PictureStage> pictures_;
    std::optional<LocalInputs> inputs_;
    std::map<std::string, LocalDocument> local_;
    std::unique_ptr<std::counting_semaphore<>> looking_;
    std::function<bool()> cancelled_;
    std::atomic<StepLog*> log_ = nullptr;  // the run's own, the same for each of its pages
    std::atomic<RunSpend*> spend_ = nullptr;
    ModelLog* models_ = nullptr;
};

}  // namespace ghn::ai
