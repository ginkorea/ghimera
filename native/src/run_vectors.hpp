// Vectors of a run, kept in its log ([scoring.run_encoding_recovery]): each batch is written down
// before it is sent and its vectors after, so a run that is picked up again reads them instead of
// paying twice. After a call that gave no vectors nothing more is sent, because it is unknown what
// became of it.
#pragma once
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "run_steps.hpp"
#include "scoring.hpp"

namespace ghn::ai {

struct EncodingSpend {
    long long calls = 0, chars = 0;
};

// The rows about a run's encoding calls, checked one by one: each call is one the recipe makes for a page
// whose reading is in the log, and each kept vector is the answer to one call. Throws JournalError.
class EncodingRows {
public:
    // `header` also ties the calls to their run.
    explicit EncodingRows(std::optional<ScoringRules> rules, const json::Value* header = nullptr);
    void take(const StepRows& rows);                                       // those since the last time
    void check_call(const json::Value& row, const StepRows& rows) const;  // whether this call may come next
    const EncodingSpend& spent() const { return spent_; }

private:
    std::optional<ScoringRules> rules_;
    std::string scoring_sha256_;
    const json::Value* header_;
    std::map<long long, const json::Value*> calls_, kept_;  // by the call's place: its row, its answer's row
    std::set<long long> ended_;
    EncodingSpend spent_;
    size_t taken_ = 0;
};
EncodingSpend check_encoding_rows(const json::Value& config, const StepRows& rows, const json::Value* header = nullptr);

class RunVectors : public VectorLog {
public:
    // `header_sha256` is the digest of what the run was started with. `room` is told the sizes of the two rows of
    // a call before it is sent, and throws when the log cannot take them.
    RunVectors(const ScoringRules& rules, std::string run_id, std::string header_sha256, StepLog& log, RunSpend& spend,
               std::function<void(const std::vector<long long>&)> room = {});
    // Throws AiError model_unavailable while an earlier call is without an answer.
    std::vector<std::vector<double>> encode(const json::Value& scope, const std::string& purpose, BatchEncoder& encoder,
                                            const std::vector<std::string>& texts) override;

private:
    std::vector<std::vector<double>> batch(const json::Value& scope, const std::string& purpose, BatchEncoder& encoder, size_t start,
                                           const std::vector<std::string>& texts);

    json::Value scoring_;
    std::string run_id_, header_sha256_;
    long long max_result_bytes_;
    StepLog& log_;
    RunSpend& spend_;
    std::function<void(const std::vector<long long>&)> room_;
    EncodingRows rows_;
    std::set<long long> read_;  // kept answers this process has used, each one once
    std::mutex mu_;
};

// Calls in the log that have no vectors: what holds a run.
std::vector<long long> unknown_encodings(const StepRows& rows);

}  // namespace ghn::ai
