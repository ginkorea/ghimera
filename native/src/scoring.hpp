// Scoring by meaning ([scoring]): a page's passages and links as vectors, compared with the question's
// vector or with fixed reference vectors. A score orders what is read next and picks the passages a
// judge sees. It is a similarity, never a probability, and never decides whether a page is kept.
#pragma once
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "ai_client.hpp"
#include "evidence.hpp"
#include "run_steps.hpp"

namespace ghn::ai {

struct ScoringRules {
    std::string schema;
    EmbeddingService encoder;
    std::optional<EmbeddingService> query_encoder;
    bool by_intent = false;         // compare with the question itself; else with pinned vectors
    std::string references_sha256;  // the pinned vectors' digest
    long long window_chars = 0, overlap_chars = 0, max_windows = 0, max_links = 0, max_reference_chunks = 0, max_anchor_chars = 0;
    double keyword_weight = 0;
    bool log_vectors = false;  // run_encoding_recovery: vectors are kept in the run's log
    json::Value record;

    const EmbeddingService& intent_encoder() const { return query_encoder ? *query_encoder : encoder; }
};
ScoringRules read_scoring(const json::Value& raw, const std::string& where = "scoring");

// Vectors to compare with, chimera.embedding-references/1.
class References {
public:
    explicit References(json::Value record);  // throws std::invalid_argument
    const json::Value& record() const { return record_; }
    const std::string& sha256() const { return sha256_; }
    // The best cosine of a vector with any of them, and which one gave it.
    std::pair<double, size_t> nearest(const std::vector<double>& vector) const;

private:
    json::Value record_;
    std::string sha256_;
    std::vector<std::vector<double>> units_;
};
References read_references(const std::string& path, const ScoringRules& rules);  // the file named beside the recipe

// The page cannot be scored or read, which says nothing about the run.
struct PageRefused : AiError {
    using AiError::AiError;
};

struct Question {
    std::string text;
    std::vector<std::string> seeds;
    json::Value json() const;
};

double keyword_score(const std::string& question, const PageLink& link);  // 1 when a word of the question is in it
// The address and words of a link as they are encoded, cut to the encoder's limit, and how much was cut.
std::pair<std::string, long long> link_input(const PageLink& link, const ScoringRules& rules);
// The passages encoded, [start, end) in characters: those that hold most words of the question, in page order.
std::vector<std::pair<long long, long long>> scored_windows(const std::string& text, const std::string& question, const ScoringRules& rules);
// Python's math.fsum: the exact sum, rounded once, so both cores get the same last digit.
double exact_sum(const std::vector<double>& values);

class PageScorer {
public:
    virtual ~PageScorer() = default;
    // The page's links with their scores, best first. What was asked and found goes into the log.
    virtual std::vector<PageLink> score(const Question& question, const KeptPage& page, StepLog& log, RunSpend& spend) = 0;
};

class KeywordScorer : public PageScorer {
public:
    std::vector<PageLink> score(const Question& question, const KeptPage& page, StepLog& log, RunSpend& spend) override;
};

// Keeps the vectors of a run where a later process finds them. `scope` names the question, the page, the row of
// its reading, its windows and links (ghimera RunEncodingScope); `purpose` is "intent" or "source".
class VectorLog {
public:
    virtual ~VectorLog() = default;
    virtual std::vector<std::vector<double>> encode(const json::Value& scope, const std::string& purpose, BatchEncoder& encoder,
                                                    const std::vector<std::string>& texts) = 0;
};

class MeaningScorer : public PageScorer {
public:
    struct Options {
        std::optional<References> references;  // for pinned vectors
        RetryPolicy retry;
        std::function<void(double)> sleep;
        bool keep_readings = false;  // log the text that is scored, for passages judged later
        VectorLog* vectors = nullptr;  // needed with run_encoding_recovery
    };
    MeaningScorer(ScoringRules rules, BatchEncoder& passages, BatchEncoder& queries, Options options);
    std::vector<PageLink> score(const Question& question, const KeptPage& page, StepLog& log, RunSpend& spend) override;

private:
    json::Value read_from(const KeptPage& page, StepLog& log) const;
    const References& references(const Question& question, StepLog& log, RunSpend& spend, const json::Value& scope);
    std::vector<std::vector<double>> encode(BatchEncoder& encoder, const std::vector<std::string>& texts, const json::Value& url, StepLog& log, RunSpend& spend);

    ScoringRules rules_;
    BatchEncoder &passages_, &queries_;
    Options options_;
    std::optional<References> intent_;
    std::string intent_sha256_;
    std::mutex intent_mu_, turn_;
};

// The place of the row that holds how this page's text was read, or -1.
long long parser_row(const KeptPage& page, const StepRows& rows);

}  // namespace ghn::ai
