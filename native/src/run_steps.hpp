// The ordered log of one run for a question, and the count of what it used. Every step is one row in
// the shape of the Python core's ledger, and later steps are checked against earlier ones. Nothing
// here limits a run: it counts and never stops it.
#pragma once
#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn::ai {

using StepRows = std::vector<const json::Value*>;

// A row with what the step has to say; whoever appends it gives it its place and its empty fields.
json::Value step(const std::string& event, const std::string& reason, std::initializer_list<json::Member> said = {});
// The same row as the Python core writes it: every field that is always there, in its order.
json::Value whole_step(const json::Value& row, long long sequence);

class StepLog {
public:
    virtual ~StepLog() = default;
    virtual long long append(json::Value row) = 0;  // its place in the log; throws when it cannot be kept
    virtual StepRows rows() const = 0;              // they stay valid while the log lives
};

class MemoryLog : public StepLog {
public:
    // `keep` is given each whole row before the row counts. `earlier` are the rows of a run that goes on.
    explicit MemoryLog(std::function<void(const json::Value&)> keep = {}, const json::Array& earlier = {});
    long long append(json::Value row) override;
    StepRows rows() const override;

private:
    std::function<void(const json::Value&)> keep_;
    std::deque<json::Value> rows_;
    mutable std::mutex mu_;
};

struct RunSpend {
    std::atomic<long long> fetches = 0, bytes_read = 0, judge_calls = 0, search_calls = 0, encoding_calls = 0, encoding_chars = 0, rerank_calls = 0,
                           rerank_pairs = 0, rerank_chars = 0, semantic_calls = 0, semantic_review_calls = 0, identity_proposal_calls = 0,
                           identity_review_calls = 0, local_inputs = 0, local_input_bytes = 0;

    // Pages only: a search costs a fetch too, but it is no page and never makes a run look exhausted.
    long long page_fetches() const { return std::max(0LL, fetches.load() - search_calls.load()); }
    // What the rows of a run that goes on had used. `config`: its recipe, which says whether a person's browser is watched.
    void restore(const StepRows& rows, const json::Value& config = {});
    json::Value json() const;            // every count that is not zero, and always the first three
};

}  // namespace ghn::ai
