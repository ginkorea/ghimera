// What a run reads, one operation for each page: written down before the request, with the answer as it
// came before anything is made of it, and with how it ended. After a crash the operations show exactly
// what is finished, what was received and not finished, and what may never have been received.
// It stands beside the run's log, as RUN_ID/source-work/operations.sqlite, and is the Python version's.
#pragma once
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "private_store.hpp"
#include "run_journal.hpp"

namespace ghn {

class SourceWorkError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

json::Value source_work_policy(const json::Value& table);  // [source_work], with its defaults; throws record::RecordError

// One page of one host, as a request that the records can hold.
std::string local_address(const json::Value& request);  // of a LocalSourceRequest
json::Value source_request(const std::string& url, const std::vector<std::string>& content_types);

class SourceWork {
public:
    // For a run whose log has just begun; its recipe holds [source_work].
    static std::unique_ptr<SourceWork> create(const RunJournal& journal);
    // An existing store, to read. Nothing in it changes until take_over().
    static std::unique_ptr<SourceWork> open(const JournalPolicy& policy, const std::string& run_id);
    // Makes this the one writer. False while the run that owns the store is alive.
    bool take_over();

    // `ledger_start` and `ledger_end` say how many rows the run's log had by then.
    std::string begin(const json::Value& request, long long ledger_start);  // the operation's id
    void acquired(const std::string& id, const json::Value& page);           // a Page record
    void processing(const std::string& id);
    void processed(const std::string& id, long long ledger_end, const json::Value& result = {});  // a Document record, or null
    void refused(const std::string& id, const std::string& reason, long long ledger_end, bool cancelled = false);
    // An original from a library, taken in again without a request.
    std::string retained(const json::Value& original, long long ledger_start);

    // The queue of what is still to be read, when the recipe has [source_work.frontier].
    void enqueue(const std::vector<json::Value>& requests, double priority, long long ledger_start);
    void discard(const json::Value& request, const std::string& reason, long long ledger_end);
    std::vector<json::Value> queued() const;  // SourceFrontierEntry records not begun or discarded, in order

    std::optional<std::string> state(const std::string& id) const;
    json::Value operation(const std::string& id) const;
    std::vector<std::string> unfinished() const;  // ids, in order
    std::vector<std::string> operations() const;  // the ids of all, in order
    const std::string& run_id() const { return run_id_; }

    struct Report {
        long long operations = 0, queued = 0, local_queued = 0;
        bool writer_active = false, frontier = false;
        std::vector<std::string> unresolved;  // unfinished, and nobody is working on them
    };
    // Reads and checks every operation and changes nothing.
    Report report() const;

private:
    SourceWork(const JournalPolicy& journal, std::string run_id, const json::Value& config, const std::string& header_sha256, bool create);
    struct Known {
        long long sequence = 0, reserved = 0;
        std::string state;
    };
    json::Value read(const std::string& id) const;
    json::Value checked(const std::string& id, const std::string& payload, const std::string& sha256, long long sequence) const;
    long long reserved(const json::Value& operation, size_t bytes) const;
    void write(json::Value operation);
    void end(const std::string& id, const std::string& state, const std::string& reason, long long ledger_end, const json::Value& result);
    void load();
    std::vector<json::Value> frontier() const;
    void write_frontier(const std::vector<json::Value>& entries);

    std::string run_id_, header_sha256_, form_;
    JournalPolicy journal_;
    json::Value policy_;
    std::unique_ptr<PrivateDatabase> database_;
    std::map<std::string, Known> known_;
    long long reserved_ = 0, frontier_bytes_ = 0;
    std::map<std::string, json::Value> queue_;
    mutable std::recursive_mutex mu_;
};

}  // namespace ghn
