// Putting found passages in a better order with a local relevance model, whose files a person declares.
// The optional CPU engine implements PairModel in a private helper.
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "retrieval.hpp"

namespace ghn::corpus {

struct CorpusConfig;

struct RerankPolicy {
    json::Value record;
    std::string runtime, model_id, revision, model_directory;
    struct Artifact { std::string path, sha256; };
    std::vector<Artifact> artifacts;
    long long max_artifact_bytes = 0, batch_size = 0, max_pairs = 0, max_pair_tokens = 0, max_input_chars = 0;
    long long max_request_bytes = 0, max_response_bytes = 0, max_passages_per_document = 0, max_source_documents = 0;
    double timeout_seconds = 0;
    bool operator==(const RerankPolicy& other) const { return record == other.record; }
};
RerankPolicy read_rerank_policy(const json::Value& raw, const std::string& where);

// The declared model files: all there, nothing beside them, and unchanged. Empty when they are.
std::string artifact_problem(const RerankPolicy& policy);

struct RerankCandidate {
    long long passage = 0;
    std::string document_id, passage_sha256, text, language;
    double cosine = 0;
};

struct RerankRequest {
    RerankPolicy policy;
    std::string query;
    std::vector<RerankCandidate> candidates;
    json::Value record;
    std::string sha256;
    long long input_chars = 0;
};
RerankRequest read_rerank_request(const json::Value& record);
RerankRequest rerank_request(const RerankPolicy& policy, const std::string& corpus_id, const std::string& config_sha256,
                             long long generation, const std::string& query, std::vector<RerankCandidate> candidates);

// Throws unless the scores answer every candidate of this request once, whole.
void check_scores(const json::Value& scores, const RerankRequest& request);

struct RerankChoice {
    json::Value record;  // ghimera.reranking-evidence/1, with a reason for every candidate
    std::vector<long long> selected;
};
RerankChoice choose_reranked(const RerankRequest& request, const json::Value& scores, long long top_k, double minimum_cosine,
                             const std::vector<std::string>& languages);

class PassageReranker {
public:
    virtual ~PassageReranker() = default;
    virtual const RerankPolicy& policy() const = 0;
    virtual void prepare() = 0;  // everything that can fail before a vector is paid for
    virtual json::Value score(const RerankRequest& request) = 0;  // ghimera.rerank-scores/1
};

// A loaded model and its tokenizer. Texts are never cut to fit.
class PairModel {
public:
    virtual ~PairModel() = default;
    virtual std::vector<long long> token_lengths(const std::string& query, const std::vector<std::string>& texts) = 0;
    virtual std::vector<double> predict(const std::string& query, const std::vector<std::string>& texts) = 0;
};
json::Value score_pairs(const RerankRequest& request, PairModel& model);

// The reranker for a policy's runtime, or an error that names the library this build lacks.
std::unique_ptr<PassageReranker> make_reranker(const RerankPolicy& policy);

// Whoever owns a run's log and limits stands between the store and the model (rerank_run.hpp).
class RerankInvoker {
public:
    virtual ~RerankInvoker() = default;
    virtual bool replaying() const = 0;
    virtual void admit(const CorpusConfig& corpus, const std::string& corpus_id, const std::string& query,
                       const HybridPolicy& retrieval, std::optional<long long> generation) = 0;
    struct Scored { json::Value scores, evidence; };
    virtual Scored score(const RerankRequest& request, PassageReranker& reranker, const CorpusConfig& corpus, const json::Value& retrieval) = 0;
};

}  // namespace ghn::corpus
