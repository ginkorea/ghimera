#include "compat/mtproto.hpp"
#include "worker.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <utility>

#include "rx.hpp"
#include "state.hpp"
#include "strict.hpp"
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

namespace {
using Clock = std::chrono::steady_clock;
constexpr size_t kMaxFrame = 64u << 20;
constexpr auto kCancellationPoll = std::chrono::milliseconds(100);

double document_timeout(const json::Value& hello) {
    const auto* advertised = hello.find("document_timeout_seconds");
    if (!advertised || !advertised->is_number()) return 0.0;
    const auto seconds = advertised->as_number();
    if (!std::isfinite(seconds) || seconds <= 0) return 0.0;
    return std::min(seconds, 86400.0);
}

std::optional<json::Array> read_document_policy_digests(const json::Value& hello) {
    const auto* policies = hello.find("document_policy_digests");
    if (!policies) return std::nullopt;
    if (!policies->is_array()) return json::Array{};
    for (const auto& policy : policies->as_array()) {
        if (!policy.is_string()) return json::Array{};
        const auto& digest = policy.as_string();
        if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos)
            return json::Array{};
    }
    return policies->as_array();
}

void ready(int fd, short events, Clock::time_point deadline, const std::function<bool()>& cancelled) {
    for (;;) {
        if (cancelled && cancelled()) throw std::runtime_error("worker: request cancelled");
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) throw std::runtime_error("worker: request deadline exceeded");
        pollfd p{fd, events, 0};
        int rc = ::poll(&p, 1, static_cast<int>(cancelled ? std::min<long long>(left, kCancellationPoll.count()) : left));
        if (rc > 0 && (p.revents & events)) return;
        if (rc < 0 && errno == EINTR) continue;
        if (rc == 0) continue;
        throw std::runtime_error("worker: transport closed");
    }
}

bool reap(pid_t pid) {
    int status = 0;
    pid_t result;
    do { result = ::waitpid(pid, &status, WNOHANG); } while (result < 0 && errno == EINTR);
    return result != 0;
}

}  // namespace

WorkerPool read_worker_pool(const json::Value& raw) {
    strict::Model m(raw, "worker_pool");
    WorkerPool pool;
    m.literal("schema", "", {"ghimera.worker-pool/1"}, true);
    pool.processes = static_cast<int>(m.integer("processes", 1, 1, 32));
    pool.directory = m.str("directory", "", true);
    if (pool.directory.size() < 2 || pool.directory.front() != '/') strict::refuse("worker_pool.directory", "is an absolute path of its own");
    pool.packages = m.strs("packages");
    for (const auto& package : pool.packages)
        if (package.empty() || package.front() != '/' || package.back() == '/') strict::refuse("worker_pool.packages", "holds absolute paths of package folders");
    pool.environment = m.strs("environment");
    static const Regex name(R"(\A[A-Za-z_][A-Za-z0-9_]*\z)");
    for (const auto& variable : pool.environment)
        if (!name.search(variable) || starts_with(variable, "LD_") || variable == "PYTHONPATH") strict::refuse("worker_pool.environment", "names variables to hand on, never values, LD_* or PYTHONPATH");
    m.finish();
    return pool;
}

WorkerCode::WorkerCode(const std::vector<std::string>& packages) {
    namespace fs = std::filesystem;
    const auto refuse = [](const std::string& path, const char* why) { throw std::runtime_error("worker code " + path + " " + why); };
    std::map<std::string, std::string> files;
    for (const auto& package : packages) {
        const fs::path root(package);
        if (fs::is_symlink(root) || !fs::is_directory(root)) refuse(package, "is not a real folder");
        for (fs::recursive_directory_iterator entry(root), end; entry != end; ++entry) {
            const auto& path = entry->path();
            const auto name = path.filename().string();
            if (entry->is_directory() && !entry->is_symlink()) {
                if (name == "__pycache__") entry.disable_recursion_pending();
                continue;
            }
            const bool code = path.extension() == ".py" || name == "py.typed";
            if (entry->is_symlink() && (code || fs::is_directory(path))) refuse(path, "is a link");
            if (!code) continue;
            const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            File file(fd < 0 ? nullptr : ::fdopen(fd, "rb"), std::fclose);
            struct stat before{}, after{};
            if (!file || ::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode)) refuse(path, "is not a readable file");
            auto bytes = read_file_at(file.get(), 0, static_cast<size_t>(before.st_size) + 1);
            if (::fstat(fd, &after) != 0 || bytes.size() != static_cast<size_t>(before.st_size) || after.st_size != before.st_size ||
                after.st_mtim.tv_nsec != before.st_mtim.tv_nsec || after.st_mtim.tv_sec != before.st_mtim.tv_sec) refuse(path, "changed while it was read");
            if (!files.emplace(root.filename().string() + "/" + fs::relative(path, root).string(), std::move(bytes)).second) refuse(path, "repeats");
        }
        if (!files.contains(root.filename().string() + "/__init__.py")) refuse(package, "is not a Python package");
    }
    std::string inventory;
    for (auto& [path, bytes] : files) {
        inventory += path + '\0' + std::to_string(bytes.size()) + '\0' + sha256_hex(bytes) + '\0';
        files_.emplace_back(path, std::move(bytes));
    }
    digest_ = sha256_hex(inventory);
}

std::string WorkerCode::copy_into(const std::string& directory) const {
    auto root = directory + "/package-XXXXXX";
    if (!::mkdtemp(root.data())) throw std::runtime_error("worker: cannot make a private copy of its code");
    try {
        for (const auto& [path, bytes] : files_) {
            const auto target = root + "/" + path;
            make_dirs(target.substr(0, target.rfind('/')), 0700);
            if (!create_exclusive(target, bytes, 0400)) throw std::runtime_error("worker: cannot copy its code");
        }
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root))
            if (entry.is_directory()) std::filesystem::permissions(entry.path(), std::filesystem::perms(0500));
        std::filesystem::permissions(root, std::filesystem::perms(0500));
    } catch (...) {
        remove(root);
        throw;
    }
    return root;
}

void WorkerCode::remove(const std::string& copy) {
    if (copy.empty()) return;
    namespace fs = std::filesystem;
    std::error_code error;
    // A crashed worker may have left links. Only reopen real directories
    // in the private package tree. Never change the target of a link.
    const auto unlock = [&](const fs::path& directory) {
        fs::permissions(directory, fs::perms(0700), fs::perm_options::replace | fs::perm_options::nofollow, error);
    };
    if (fs::is_directory(fs::symlink_status(copy, error))) {
        unlock(copy);
        for (fs::recursive_directory_iterator entry(copy, error), end; !error && entry != end; entry.increment(error))
            if (fs::is_directory(entry->symlink_status(error))) unlock(entry->path());
    }
    fs::remove_all(copy, error);
}

Worker::Worker(std::vector<std::string> argv, double timeout_seconds, double startup_timeout_seconds,
               const std::function<bool()>& cancelled, WorkerPool pool)
    : argv_(std::move(argv)), timeout_(timeout_seconds), pool_(std::move(pool)), children_(static_cast<size_t>(pool_.processes)) {
    if (argv_.empty()) throw std::runtime_error("worker: empty command");
    if (!pool_.packages.empty()) code_.emplace(pool_.packages);
    if (!pool_.directory.empty()) {
        State::prepare_directory(pool_.directory, true, "worker directory");
        directory_lock_ = ::open(pool_.directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_lock_ < 0 || ::flock(directory_lock_, LOCK_EX | LOCK_NB) != 0) {
            if (directory_lock_ >= 0) ::close(directory_lock_);
            throw std::runtime_error("worker: another collector uses the directory " + pool_.directory);
        }
    }
    try {
        if (directory_lock_ >= 0) {
            for (const auto& left : std::filesystem::directory_iterator(pool_.directory))
                if (starts_with(left.path().filename().string(), "package-")) WorkerCode::remove(left.path());
        }
        json::Value hello = call("hello", json::Value::object(), startup_timeout_seconds, cancelled);
        if (const json::Value* ops = hello.find("ops"))
            for (const auto& o : ops->as_array()) ops_.push_back(o.as_string());
        if (supports("read_document")) {
            document_timeout_ = document_timeout(hello);
            document_policy_digests_ = read_document_policy_digests(hello);
            for (auto& child : children_)
                if (child.socket >= 0) child.document_policy_digests = document_policy_digests_;
        }
    } catch (...) {
        for (auto& child : children_) stop(child);
        if (directory_lock_ >= 0) ::close(directory_lock_);
        throw;
    }
}

Worker::~Worker() {
    for (auto& child : children_) stop(child);
    if (directory_lock_ >= 0) ::close(directory_lock_);
}

void Worker::start(Child& child) {
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
        throw std::runtime_error("worker: socket pair failed");
    std::vector<std::string> environment;
    if (!pool_.directory.empty()) {
        if (code_) {
            try { child.code = code_->copy_into(pool_.directory); }
            catch (...) { ::close(pair[0]); ::close(pair[1]); throw; }
        }
        environment = {"PATH=" + env("PATH"), "HOME=" + pool_.directory, "TMPDIR=" + pool_.directory, "LANG=C.UTF-8", "PYTHONDONTWRITEBYTECODE=1", "PYTHONNOUSERSITE=1"};
        if (code_) environment.push_back("PYTHONPATH=" + child.code);
        for (const auto& name : pool_.environment)
            if (const char* value = std::getenv(name.c_str())) environment.push_back(name + "=" + value);
    }
    std::vector<char*> variables;
    for (auto& one : environment) variables.push_back(one.data());
    variables.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc != 0) {
        ::close(pair[0]);
        ::close(pair[1]);
        throw std::runtime_error("worker: cannot initialize child actions");
    }
    std::vector<char*> args;
    for (auto& a : argv_) args.push_back(a.data());
    args.push_back(nullptr);
    pid_t pid = -1;
    rc = posix_spawn_file_actions_adddup2(&actions, pair[1], STDIN_FILENO);
    if (!rc) rc = posix_spawn_file_actions_adddup2(&actions, pair[1], STDOUT_FILENO);
    const bool apart = pool_.sealed || !pool_.directory.empty();
    // A native library can write diagnostics while the loader is still
    // starting. Only the helper protocol may return errors about private inputs.
    if (!rc && pool_.sealed) rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (!rc && apart) rc = posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
    if (!rc && !pool_.directory.empty()) rc = posix_spawn_file_actions_addchdir_np(&actions, pool_.directory.c_str());
    if (!rc) rc = posix_spawnp(&pid, args[0], &actions, nullptr, args.data(), apart ? variables.data() : environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(pair[1]);
    if (rc != 0) {
        ::close(pair[0]);
        WorkerCode::remove(std::exchange(child.code, {}));
        throw std::runtime_error("worker: cannot start process");
    }
    child.pid = pid;
    child.socket = pair[0];
}

void Worker::stop(Child& child, bool child_cleanup) {
    if (child.socket >= 0) ::close(child.socket);
    child.socket = -1;
    child.buffer.clear();
    const auto pid = std::exchange(child.pid, -1);
    if (pid <= 0) return;
    if (child_cleanup && !reap(pid)) {
        // Let asyncio cancel the operation and reap its isolated child before terminating the worker.
        ::kill(pid, SIGINT);
        for (int attempt = 0; attempt < 300 && !reap(pid); ++attempt) ::usleep(20000);
    }
    if (!reap(pid)) {
        ::kill(pid, SIGTERM);
        for (int attempt = 0; attempt < 10 && !reap(pid); ++attempt) ::usleep(20000);
        if (!reap(pid)) {
            ::kill(pid, SIGKILL);
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
    }
    WorkerCode::remove(std::exchange(child.code, {}));
}

// A session or a person's browser belongs to one process, so those calls always go to the same one.
Worker::Child* Worker::idle(const std::string& op) {
    if (op == compat::mtproto::poll || op == "attended_page") return children_.front().busy ? nullptr : &children_.front();
    Child* best = nullptr;
    for (auto child = children_.rbegin(); child != children_.rend(); ++child)
        if (!child->busy && (!best || (best->socket < 0 && child->socket >= 0))) best = &*child;
    return best;
}

std::string Worker::read_line(Child& child, Deadline deadline, const std::function<bool()>& cancelled) {
    for (;;) {
        size_t nl = child.buffer.find('\n');
        if ((nl == std::string::npos ? child.buffer.size() : nl) > kMaxFrame)
            throw std::runtime_error("worker: answer over 64 MiB");
        if (nl != std::string::npos) {
            std::string line = child.buffer.substr(0, nl);
            child.buffer.erase(0, nl + 1);
            return line;
        }
        ready(child.socket, POLLIN, deadline, cancelled);
        char buf[65536];
        ssize_t n = ::recv(child.socket, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) throw std::runtime_error("worker: exited");
        child.buffer.append(buf, static_cast<size_t>(n));
    }
}

void Worker::send_line(Child& child, const json::Value& value, Deadline deadline, const std::function<bool()>& cancelled) {
    std::string line = json::dump(value) + "\n";
    if (line.size() > kMaxFrame) throw std::runtime_error("worker: request over 64 MiB");
    for (size_t off = 0; off < line.size();) {
        ready(child.socket, POLLOUT, deadline, cancelled);
        auto n = ::send(child.socket, line.data() + off, line.size() - off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) throw std::runtime_error("worker: cannot send the request");
        off += static_cast<size_t>(n);
    }
}

json::Value Worker::exchange(Child& child, const std::string& op, json::Value args, Deadline deadline,
                             const std::function<bool()>& cancelled,
                             const std::function<bool(const std::string&)>& authorize, const Resource& resource) {
    json::Value request = args.is_object() ? std::move(args) : json::Value::object();
    const auto id = std::to_string(child.next_id++);
    request.set("schema", "ghimera.worker/1");
    request.set("id", id);
    request.set("op", op);
    send_line(child, request, deadline, cancelled);
    for (;;) {
        auto result = json::parse(read_line(child, deadline, cancelled));
        if (result.str("schema") != "ghimera.worker/1" || result.str("id") != id)
            throw std::runtime_error("worker: answer does not match the request");
        if (result.has("resource")) {
            const auto url = result.str("resource");
            const auto max_bytes = result.integer("max_bytes");
            if (!resource || result.has("ok") || result.has("authorize") || url.empty() ||
                url.size() > 16384 || max_bytes <= 0 || max_bytes > 8 * 1024 * 1024)
                throw std::runtime_error("worker: unexpected resource request");
            auto reply = resource(url, max_bytes);
            reply.set("schema", "ghimera.worker/1");
            reply.set("id", id);
            send_line(child, reply, deadline, cancelled);
            continue;
        }
        if (!result.has("authorize")) return result;
        const auto method = result.str("authorize");
        if (!authorize || result.has("ok") || method.empty() || method.size() > 64)
            throw std::runtime_error("worker: unexpected authorization request");
        json::Value reply = json::Value::object();
        reply.set("schema", "ghimera.worker/1");
        reply.set("id", id);
        const bool granted = authorize(method);
        reply.set("granted", granted);
        if (!granted) deadline = std::min(deadline, Clock::now() + std::chrono::seconds(3));
        send_line(child, reply, deadline, cancelled);
    }
}

json::Value Worker::call(const std::string& op, json::Value args, double timeout_seconds,
                         const std::function<bool()>& cancelled,
                         const std::function<bool(const std::string&)>& authorize, const Resource& resource,
                         Timing* timing) {
    const auto queued = Clock::now();
    const auto deadline_after = [&](double seconds) {
        return queued + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
    };
    const bool document = op == "read_document" && timeout_seconds <= 0;
    const auto operation_deadline = [&] {
        if (timeout_seconds > 0) return deadline_after(timeout_seconds);
        const auto advertised = document ? document_timeout_.load() : 0.0;
        return deadline_after(advertised > 0 ? advertised : timeout_);
    };
    const auto wait_deadline = operation_deadline();
    std::unique_lock guard(mu_);
    Child* found = nullptr;
    for (;;) {
        const auto now = Clock::now();
        if (timing) *timing = {std::chrono::duration<double>(now - queued).count(), 0};
        if (cancelled && cancelled()) throw std::runtime_error("worker: request cancelled");
        if (now >= wait_deadline) throw std::runtime_error("worker: request deadline exceeded");
        const auto next_check = cancelled ? std::min(wait_deadline, now + kCancellationPoll) : wait_deadline;
        if ((found = idle(op))) break;
        freed_.wait_until(guard, next_check);
    }
    auto& child = *found;
    child.busy = true;
    guard.unlock();
    struct Release {
        Worker& worker;
        Child& child;
        ~Release() {
            std::lock_guard lock(worker.mu_);
            child.busy = false;
            worker.freed_.notify_all();
        }
    } release{*this, child};
    const auto acquired = Clock::now();
    if (timing) *timing = {std::chrono::duration<double>(acquired - queued).count(), 0};
    if (cancelled && cancelled()) throw std::runtime_error("worker: request cancelled");
    if (acquired >= wait_deadline) throw std::runtime_error("worker: request deadline exceeded");
    auto deadline = child.socket < 0 && document ? deadline_after(timeout_) : operation_deadline();
    if (acquired >= deadline) throw std::runtime_error("worker: request deadline exceeded");
    struct MeasureOccupation {
        Timing* timing;
        Deadline acquired;
        ~MeasureOccupation() {
            if (timing) timing->occupied_seconds = std::chrono::duration<double>(Clock::now() - acquired).count();
        }
    } measure{timing, acquired};
    json::Value result;
    bool policy_unavailable = false;
    try {
        if (child.socket < 0) {
            start(child);
            if (op != "hello") {
                auto hello = exchange(child, "hello", json::Value::object(), deadline, cancelled);
                auto* commands = hello.find("ops");
                if (!commands || !commands->is_array() ||
                    std::find(commands->as_array().begin(), commands->as_array().end(), json::Value(op)) == commands->as_array().end())
                    throw std::runtime_error("worker: restarted process does not serve the requested capability");
                document_timeout_ = document_timeout(hello);
                child.document_policy_digests = read_document_policy_digests(hello);
                if (document_policy_digests_ && !child.document_policy_digests) child.document_policy_digests = json::Array{};
                deadline = operation_deadline();
            }
        }
        if (op == "read_document" && child.document_policy_digests) {
            const auto digest = json::Value(args.str("config_digest"));
            const auto& policies = *child.document_policy_digests;
            policy_unavailable = std::find(policies.begin(), policies.end(), digest) == policies.end();
        }
        if (!policy_unavailable) result = exchange(child, op, std::move(args), deadline, cancelled, authorize, resource);
    } catch (...) {
        stop(child, (op == "render" && static_cast<bool>(resource)) || op == "read_document");
        throw;
    }
    if (pool_.fresh && op != "hello") stop(child);
    if (policy_unavailable) throw std::runtime_error("worker: document policy unavailable");
    if (result.has("last")) stop(child);  // it ends after this answer; the next call starts a fresh one
    const auto* ok = result.find("ok");
    if (!ok || !ok->is_bool() || !ok->as_bool())
        throw std::runtime_error("worker refused " + op + ": " + result.str("code"));
    return result;
}

bool Worker::supports(const std::string& op) const {
    for (const auto& o : ops_)
        if (o == op) return true;
    return false;
}

}  // namespace ghn
