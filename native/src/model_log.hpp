// Calls to language models, kept in the run's log (run_journal.hpp). The call is written down before
// it is sent, and its answer after. A run that is picked up again reads kept answers instead of asking
// twice, and asks nothing while an earlier call may or may not have reached the server: a person
// decides that (observe_unknown_call, decide_unknown_call; ghimera-native model-calls).
//
// The recipe turns it on with [model_work], and keeps answers with [model_work.results].
#pragma once
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "ai.hpp"
#include "run_journal.hpp"

namespace ghn {

struct ModelCall {
    std::string phase;    // plan, assessment, answer, review, verdict, grade, semantic_extract, ...
    json::Value model;    // model_identity(...)
    std::string request;  // the exact input
    bool wire = false;    // `request` is what goes over the network, not the arguments of the call
    std::string url;      // the page it is about, if any
    json::Value reranking = {};  // a rerank_reservation, which stands in the call's own row
};

struct ModelAnswer {
    std::string body;
    int status = 0;  // both only for a wire call
    std::string content_type;
    long long intent = -1, ack = -1, replay = -1;  // where it is in the log; replay: read again, nothing was sent
};

// The arguments of a call as the Python core digests them: the records it was given and its named values.
std::string port_input(const json::Array& records, const json::Value& values = json::Value::object());

// Earlier calls have an unknown outcome, so nothing is sent.
struct ModelHeld : AiError {
    std::vector<long long> calls;  // their places in the log
    explicit ModelHeld(std::vector<long long> held);
};

class ModelLog {
public:
    // `config`: a recipe with [model_work]. Kept answers to calls before `since` in the log are used up already.
    ModelLog(ai::StepLog& log, const json::Value& config, long long since = 0);
    explicit ModelLog(RunJournal& journal) : ModelLog(journal, journal.config()) {}

    // The kept answer when an earlier process of this run got one to this very call, each one once and in
    // its order; else `send`, once. An answer that cannot be written down is an error of the run. When the
    // error has the record of a complete reply (AiCallError), the answer was no and nothing is unknown.
    ModelAnswer call(const ModelCall& call, const std::function<ModelAnswer()>& send);
    // The same for a call whose answer is a record.
    json::Value record(const ModelCall& call, const std::function<json::Value()>& send);
    ModelAnswer replay(long long intent, const ModelCall& call);  // the kept answer to exactly that earlier call
    std::vector<long long> held() const { return held_; }

private:
    ModelAnswer send(const ModelCall& call, long long intent, const std::function<ModelAnswer()>& send);

    ai::StepLog& log_;
    json::Value results_;            // [model_work.results], or null
    std::vector<long long> held_;    // unknown when this process opened the log
    std::deque<long long> kept_;     // calls with a kept answer that this process has not read yet
    std::vector<json::Value> granted_;  // new attempts a person allowed
    std::mutex mu_;
};


// Throws when the rows about model calls do not hold together under the recipe that made them.
void check_model_rows(const json::Value& config, const Rows& rows, const json::Value& header);
std::vector<long long> unknown_calls(const Rows& rows);  // without those a person has decided on
// Permissions for a new attempt that a person gave, in order.
std::vector<json::Value> granted_attempts(const Rows& rows);

// The exact state a decision is about: the call, its row, and where the log stood. `snapshot_sha256` is
// the saved research state it belongs to; without one, the log's own last line stands in.
json::Value observe_unknown_call(const JournalReport& report, long long intent, std::string snapshot_sha256 = "");
struct Decided {
    json::Value decision, authorization;
};
// Gives the call up and reserves one new attempt. Sends nothing. The recipe allows it with
// [research_recovery.model_reconciliation], and only while the log still stands where it was observed.
Decided decide_unknown_call(RunJournal& journal, const json::Value& observation, const std::string& operation_id,
                            const std::string& caller, const std::string& reason);

}  // namespace ghn
