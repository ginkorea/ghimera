// Worker plugins (D8): Python only where no native equivalent exists (browser rendering, docling/
// OCR and PDF text, language detection, Telethon, the mission planner). A worker is a child
// process speaking ghimera.worker/1: one JSON object per line on stdin, one answer per line on
// stdout, matched by "id". docs/WORKER-PROTOCOL.md.
#pragma once
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

class Worker {
public:
    // `argv` is the worker command, e.g. {"/path/python", "-m", "ghimera.native_worker"}.
    explicit Worker(std::vector<std::string> argv, double timeout_seconds = 120.0);
    ~Worker();
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    // Sends one request and waits for its answer; throws std::runtime_error on a dead or slow worker.
    json::Value call(const std::string& op, json::Value args);
    bool supports(const std::string& op) const;
    const std::vector<std::string>& ops() const { return ops_; }

private:
    void start();
    void stop();
    std::string read_line();
    std::vector<std::string> argv_;
    double timeout_;
    int pid_ = -1, in_ = -1, out_ = -1;
    long next_id_ = 1;
    std::string buffer_;
    std::vector<std::string> ops_;
    std::mutex mu_;
};

std::string base64_encode(const std::string& data);

}  // namespace ghn
