// The log of one run: every step as one line that carries the digest of the line before, on the disk
// before the step counts. A sealed run has a summary that is checked against the lines. The digests
// show damage and edits; they are not a signature, since whoever owns the files can write a new log.
// Files and records are the Python version's: DIR/RUN_ID/{header.json,ledger.jsonl,summary.json}.
#pragma once
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"
#include "private_store.hpp"
#include "run_steps.hpp"

namespace ghn {

class JournalError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
struct RunHasLog : JournalError {
    using JournalError::JournalError;
};

struct JournalPolicy {
    std::string directory;
    long long max_record_bytes = 0, max_journal_bytes = 0, max_summary_bytes = 0, max_records = 0;
    json::Value record;  // as every run's header keeps it
};
JournalPolicy journal_policy(const json::Value& table);  // [journal]; throws record::RecordError

using Rows = ai::StepRows;

// A row with every field Python writes; set the others, then append it.
json::Value ledger_row(const std::string& event, const std::string& reason);
json::Value model_identity(const std::string& id, const std::string& revision, const std::string& location = "self_hosted");
void check_row(const json::Value& row);  // the rules within one row

struct JournalReport {
    json::Value header;
    std::deque<json::Value> entries;  // the rows
    json::Value summary;              // null: the run was not sealed
    bool incomplete_tail = false;     // the last line was cut off, as a power cut leaves it
    std::string header_sha256, last_entry_sha256;
    long long bytes = 0, stored_bytes = 0;

    bool complete() const { return !summary.is_null(); }
    Rows rows() const;
};

bool valid_run_id(const std::string& id);
// Reads and checks a run's log and changes nothing. Throws JournalError when it does not hold together.
JournalReport read_journal(const JournalPolicy& policy, const std::string& run_id);
// Fetches that the log's rows account for.
long long count_fetches(const json::Value& config, const Rows& rows);
std::string entry_digest(const std::string& previous, const json::Value& row);

class RunJournal : public ai::StepLog {
public:
    // `config` is the run's whole recipe and holds the policy under "journal".
    static std::unique_ptr<RunJournal> start(const JournalPolicy& policy, const std::string& run_id, const json::Value& goal,
                                             const json::Value& config, const json::Value& judge);
    // Goes on with a log that was neither sealed nor cut off, when its header is `expected` or that is null.
    static std::unique_ptr<RunJournal> resume(const JournalPolicy& policy, const std::string& run_id, const json::Value& expected = {});

    const json::Value& header() const { return header_; }
    const json::Value& config() const { return *header_.find("config"); }
    const std::string& header_sha256() const { return header_sha256_; }
    const std::string& directory() const { return path_; }  // the run's own
    bool compressed() const { return compressed_; }
    const JournalPolicy& policy() const { return policy_; }

    Rows rows() const override;  // stay valid while the journal lives
    long long size() const;
    void check_open() const;  // throws once a write failed, or the log is sealed or replaced

    // On the disk when these return; the row gets its place in the log and that place is returned.
    long long append(json::Value row) override;
    void append_all(std::vector<json::Value> rows);
    // The row is made from the rows before it, with no other row in between.
    long long append(const std::function<json::Value(const Rows&)>& make);
    // Room for rows of these sizes, asked before work whose record must fit.
    void check_capacity(const std::vector<long long>& record_bytes) const;

    // Seals the log. The last row must be a "stop" whose reason is the receipt's stop_reason.
    void finish(const json::Value& receipt, json::Array documents, json::Array retained = {});

private:
    RunJournal(const JournalPolicy& policy, const std::string& run_id);
    void active() const;
    void write(std::vector<json::Value> rows);
    Rows list() const;

    JournalPolicy policy_;
    std::string run_id_, path_, header_sha256_, previous_;
    json::Value header_;
    std::deque<json::Value> rows_;
    long long bytes_ = 0, stored_bytes_ = 0;
    std::string ledger_;
    bool compressed_ = false;
    bool closed_ = false;
    std::string failed_;  // why it takes no more
    Descriptor lease_;
    mutable std::mutex mu_;
};

}  // namespace ghn
