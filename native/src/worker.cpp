#include "worker.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <stdexcept>

#include "util.hpp"

extern char** environ;

namespace ghn {

std::string base64_encode(const std::string& data) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < data.size()) {
        unsigned v = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8) |
                     static_cast<unsigned char>(data[i + 2]);
        out += t[v >> 18];
        out += t[(v >> 12) & 63];
        out += t[(v >> 6) & 63];
        out += t[v & 63];
        i += 3;
    }
    if (i < data.size()) {
        unsigned v = static_cast<unsigned char>(data[i]) << 16;
        if (i + 1 < data.size()) v |= static_cast<unsigned char>(data[i + 1]) << 8;
        out += t[v >> 18];
        out += t[(v >> 12) & 63];
        out += i + 1 < data.size() ? t[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

Worker::Worker(std::vector<std::string> argv, double timeout_seconds) : argv_(std::move(argv)), timeout_(timeout_seconds) {
    start();
    json::Value hello = call("hello", json::Value::object());
    if (const json::Value* ops = hello.find("ops"))
        for (const auto& o : ops->as_array()) ops_.push_back(o.as_string());
}

Worker::~Worker() { stop(); }

void Worker::start() {
    int to_child[2], from_child[2];
    if (pipe2(to_child, O_CLOEXEC) != 0 || pipe2(from_child, O_CLOEXEC) != 0) throw std::runtime_error("worker: pipe failed");
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, to_child[0], 0);
    posix_spawn_file_actions_adddup2(&fa, from_child[1], 1);
    std::vector<char*> args;
    for (auto& a : argv_) args.push_back(a.data());
    args.push_back(nullptr);
    pid_t pid;
    int rc = posix_spawnp(&pid, args[0], &fa, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(to_child[0]);
    ::close(from_child[1]);
    if (rc != 0) {
        ::close(to_child[1]);
        ::close(from_child[0]);
        throw std::runtime_error(std::string("worker: cannot start ") + argv_[0] + ": " + std::strerror(rc));
    }
    pid_ = pid;
    in_ = to_child[1];
    out_ = from_child[0];
}

void Worker::stop() {
    if (in_ >= 0) ::close(in_);
    if (out_ >= 0) ::close(out_);
    in_ = out_ = -1;
    if (pid_ > 0) {
        int status = 0;
        for (int k = 0; k < 50 && waitpid(pid_, &status, WNOHANG) == 0; ++k) usleep(20000);
        if (waitpid(pid_, &status, WNOHANG) == 0) {
            kill(pid_, SIGTERM);
            waitpid(pid_, &status, 0);
        }
        pid_ = -1;
    }
}

std::string Worker::read_line() {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_);
    while (true) {
        size_t nl = buffer_.find('\n');
        if (nl != std::string::npos) {
            std::string line = buffer_.substr(0, nl);
            buffer_.erase(0, nl + 1);
            return line;
        }
        if (buffer_.size() > (64u << 20)) throw std::runtime_error("worker: answer over 64 MiB");
        double left = std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) throw std::runtime_error("worker: no answer within the deadline");
        struct pollfd p{out_, POLLIN, 0};
        int rc = ::poll(&p, 1, static_cast<int>(left * 1000) + 1);
        if (rc <= 0) continue;
        char buf[65536];
        ssize_t n = ::read(out_, buf, sizeof buf);
        if (n <= 0) throw std::runtime_error("worker: exited");
        buffer_.append(buf, static_cast<size_t>(n));
    }
}

json::Value Worker::call(const std::string& op, json::Value args) {
    std::lock_guard<std::mutex> g(mu_);
    json::Value req = args.is_object() ? args : json::Value::object();
    std::string id = std::to_string(next_id_++);
    req.set("schema", "ghimera.worker/1");
    req.set("id", id);
    req.set("op", op);
    std::string line = json::dump(req) + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t n = ::write(in_, line.data() + off, line.size() - off);
        if (n <= 0) throw std::runtime_error("worker: cannot write the request");
        off += static_cast<size_t>(n);
    }
    while (true) {
        json::Value answer = json::parse(read_line());
        if (answer.str("id") != id) continue;  // a stale answer to a request that timed out
        const json::Value* ok = answer.find("ok");
        if (!ok || !ok->is_bool() || !ok->as_bool())
            throw std::runtime_error("worker refused " + op + ": " + answer.str("code") + " " + answer.str("detail"));
        return answer;
    }
}

bool Worker::supports(const std::string& op) const {
    for (const auto& o : ops_)
        if (o == op) return true;
    return false;
}

}  // namespace ghn
