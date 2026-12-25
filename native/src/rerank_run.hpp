// Re-ranking inside a run: each one is in the run's log before the model is asked, stays within the
// limits of one call, and is never repeated by itself when its outcome is not known.
#pragma once
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "corpus.hpp"
#include "model_log.hpp"
#include "run_steps.hpp"

namespace ghn::corpus {

// research.reranking
struct ResearchReranking {
    json::Value record;
    long long max_pairs = 0, max_input_chars = 0;  // of one call
};
ResearchReranking read_research_reranking(const json::Value& raw, const std::string& where);

// Which stores, read in which way, a run may re-rank passages of.
struct ReaderBinding {
    std::string corpus_id, config_sha256;
    json::Value query_encoder, retrieval;
};

struct RerankDecision {
    std::string channel;    // discovery | retained
    std::string operation;  // the caller's name for this one piece of work
    std::optional<long long> original;  // read the answer to this earlier call again, and ask nothing
};

class RunReranking {
public:
    // `models` writes to `log` too: a re-ranking is a model call like any other.
    RunReranking(ResearchReranking policy, std::vector<ReaderBinding> readers, ModelLog& models, ai::StepLog& log);

    struct Use { long long calls = 0, pairs = 0, chars = 0; };
    Use use() const;  // from the log, whose every re-ranking is checked on the way
    std::vector<long long> unanswered() const;
    std::unique_ptr<RerankInvoker> decide(RerankDecision decision);
    // Throws unless the log holds this very call, its answer and, for a repeat, the note of reading it again.
    void check(const RerankRequest& request, const json::Value& scores, const json::Value& evidence, const std::string& channel) const;
    const ResearchReranking& policy() const { return policy_; }

private:
    class Invoker;
    void admitted(const std::string& channel, const std::string& corpus_id, const std::string& config_sha256, const json::Value& query_encoder, const json::Value& retrieval) const;

    ResearchReranking policy_;
    std::vector<ReaderBinding> readers_;
    ModelLog& models_;
    ai::StepLog& log_;
    mutable std::recursive_mutex mu_;
    std::set<std::string> active_;  // asked now, so not lost
};

}  // namespace ghn::corpus
