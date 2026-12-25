// Worker plugins (D8): Python only where no native equivalent exists (browser rendering, docling/
// OCR and PDF text, language detection, Telethon, the mission planner). A worker is a child
// process speaking ghimera.worker/1: one JSON object per line on stdin, one answer per line on
// stdout, matched by "id". docs/WORKER-PROTOCOL.md.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

// Several helper processes instead of one, each started without the collector's environment, in a
// private directory, from its own read-only copy of the helper's code (--worker-pool FILE).
struct WorkerPool {
    int processes = 1;
    std::string directory;                  // private to this user; empty: started as the collector is
    std::vector<std::string> packages;      // folders of Python code to copy; empty: the installed code
    std::vector<std::string> environment;   // variables handed on by name
    bool sealed = false;                    // our own sandboxed child (sealed.hpp): no environment, no open files of ours
    bool fresh = false;                     // a new process for every request, as for files from strangers
};
WorkerPool read_worker_pool(const json::Value& raw);

// The code files of the packages, read once and never again: what every process runs is these bytes.
class WorkerCode {
public:
    explicit WorkerCode(const std::vector<std::string>& packages);
    std::string copy_into(const std::string& directory) const;  // a new folder, read-only
    static void remove(const std::string& copy);
    const std::string& digest() const { return digest_; }

private:
    std::vector<std::pair<std::string, std::string>> files_;  // relative path, bytes
    std::string digest_;
};

class Worker {
public:
    using Resource = std::function<json::Value(const std::string&, long long)>;
    struct Timing {
        double wait_seconds = 0, occupied_seconds = 0;
    };

    // `argv` is the worker command, e.g. {"/path/python", "-m", "ghimera.native_worker"}.
    explicit Worker(std::vector<std::string> argv, double timeout_seconds = 120.0,
                    double startup_timeout_seconds = 0.0, const std::function<bool()>& cancelled = {}, WorkerPool pool = {});
    ~Worker();
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    // Sends one request and waits for its answer; throws std::runtime_error on a dead or slow worker.
    json::Value call(const std::string& op, json::Value args, double timeout_seconds = 0,
                     const std::function<bool()>& cancelled = {},
                     const std::function<bool(const std::string&)>& authorize = {},
                     const Resource& resource = {}, Timing* timing = nullptr);
    bool supports(const std::string& op) const;
    const std::vector<std::string>& ops() const { return ops_; }
    const std::optional<json::Array>& document_policy_digests() const { return document_policy_digests_; }

private:
    struct Child {
        int pid = -1, socket = -1;
        long next_id = 1;
        std::string buffer, code;
        std::optional<json::Array> document_policy_digests;
        bool busy = false;
    };
    using Deadline = std::chrono::steady_clock::time_point;
    Child* idle(const std::string& op);
    void start(Child& child);
    static void stop(Child& child, bool child_cleanup = false);
    std::string read_line(Child& child, Deadline deadline, const std::function<bool()>& cancelled);
    void send_line(Child& child, const json::Value& value, Deadline deadline, const std::function<bool()>& cancelled);
    json::Value exchange(Child& child, const std::string& op, json::Value args, Deadline deadline,
                         const std::function<bool()>& cancelled,
                         const std::function<bool(const std::string&)>& authorize = {},
                         const Resource& resource = {});
    std::vector<std::string> argv_;
    double timeout_;
    std::atomic<double> document_timeout_{0.0};
    WorkerPool pool_;
    std::optional<WorkerCode> code_;
    int directory_lock_ = -1;
    std::vector<Child> children_;
    std::vector<std::string> ops_;
    std::optional<json::Array> document_policy_digests_;
    std::mutex mu_;
    std::condition_variable freed_;
};

std::string base64_encode(const std::string& data);

}  // namespace ghn
