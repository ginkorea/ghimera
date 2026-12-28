#include "research_service.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <climits>
#include <filesystem>
#include <utility>

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "research.hpp"
#include "util.hpp"

namespace ghn::research {
namespace {
using Clock = std::chrono::steady_clock;

std::pair<Descriptor, Descriptor> channel() {
    int ends[2];
    if (::pipe2(ends, O_CLOEXEC)) throw DatabaseError("cannot open a research worker pipe");
    return {Descriptor(ends[0]), Descriptor(ends[1])};
}

// Commands are derived from the durable request, recipe and checkpoint.
// Limit the pre-fork write to PIPE_BUF so it cannot wait for the child.
Descriptor command_pipe(const std::string& data) {
    auto [input, output] = channel();
    ssize_t count;
    do {
        count = ::write(output.get(), data.data(), data.size());
    } while (count < 0 && errno == EINTR);
    if (count != static_cast<ssize_t>(data.size())) throw DatabaseError("cannot pass the research command");
    return std::move(input);
}

bool inherit(int source, int target) {
    return source == target ? ::fcntl(source, F_SETFD, 0) == 0 : ::dup2(source, target) >= 0;
}

class Child {
public:
    explicit Child(pid_t pid) : pid_(pid) {}
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int status;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
        }
    }

    Value response(int fd, const std::string& run_id, const std::function<bool()>& stopped) {
        std::string said;
        std::optional<Clock::time_point> told;
        bool open = true;
        int status = 0;
        while (open || pid_ > 0) {
            pollfd wait{open ? fd : -1, POLLIN, 0};
            const auto ready = ::poll(&wait, 1, open ? 100 : 1);
            if (ready < 0 && errno != EINTR) throw DatabaseError("cannot wait for research receipt");
            if (ready > 0) {
                char part[4096];
                const auto got = ::read(fd, part, sizeof part);
                if (got < 0 && errno != EINTR) throw DatabaseError("cannot read research receipt");
                if (!got) open = false;
                if (got > 0) {
                    if (said.size() + static_cast<size_t>(got) > 1000000)
                        throw DatabaseError("research receipt outside its byte limit");
                    said.append(part, static_cast<size_t>(got));
                }
            }
            if (pid_ < 0) continue;
            const auto result = ::waitpid(pid_, &status, WNOHANG);
            if (result == pid_) {
                pid_ = -1;
                continue;
            }
            if (result < 0 && errno != EINTR) {
                if (errno == ECHILD) pid_ = -1;
                throw DatabaseError("cannot reap research worker");
            }
            if (!told && stopped()) {
                told = Clock::now();
                ::kill(pid_, SIGTERM);
            } else if (told && Clock::now() - *told > std::chrono::seconds(5)) {
                ::kill(pid_, SIGKILL);
            }
        }
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (code == 130 || (told && code != 0 && code != 1 && code != 3))
            throw Interrupted("the research job was stopped");
        if (code != 0 && code != 1 && code != 3)
            throw std::runtime_error("research worker exited with code " + std::to_string(code) + ", see " + run_id +
                                     ".log");
        return json::parse(said);
    }

private:
    pid_t pid_;
};
}  // namespace

Executor own_process(const std::string& program, const std::string& directory, JobOptions options) {
    return [=](const Value& job, const std::string& run_id, const std::function<bool()>& stopped) -> Value {
        const auto text = record::text(record::read("CommandOptions", job));
        const auto file = directory + "/" + run_id + ".job";
        Descriptor command;
        if (program == "/proc/self/exe" && text.size() <= PIPE_BUF &&
            !std::filesystem::exists(std::filesystem::symlink_status(file)))
            command = command_pipe(text);
        else
            write_file_atomic(file, text, 0600);
        std::vector<std::string> arguments{program,
                                           "research",
                                           command ? "--job-stdin" : "--job",
                                           command ? run_id : file,
                                           "--max-job-bytes",
                                           std::to_string(text.size()),
                                           "--source",
                                           options.source,
                                           "--state",
                                           directory + "/work"};
        for (const auto& one : options.decisions)
            arguments.insert(arguments.end(), {"--decisions", one});
        for (const auto& one : options.test_servers)
            arguments.insert(arguments.end(), {"--test-server", one});
        if (!options.store.empty()) arguments.insert(arguments.end(), {"--store", options.store});
        if (options.native_only) arguments.push_back("--native-only");
        if (!options.documents.empty()) arguments.insert(arguments.end(), {"--documents", options.documents});
        std::vector<char*> argv;
        for (auto& one : arguments)
            argv.push_back(one.data());
        argv.push_back(nullptr);
        auto [from, to] = channel();
        const Descriptor log(::open((directory + "/" + run_id + ".log").c_str(),
                                    O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (!log) throw DatabaseError("cannot write the log of a research job");
        const auto parent = ::getpid();
        const auto child = ::fork();
        if (child < 0) throw DatabaseError("cannot start research worker");
        if (!child) {
            // A live supervisor sends SIGTERM for orderly shutdown. Once it
            // dies, an orphan must not commit replies across a new writer's
            // recovery decision. Check for death before prctl took effect too.
            if (::prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || ::getppid() != parent ||
                (command && !inherit(command.get(), STDIN_FILENO)) || !inherit(to.get(), STDOUT_FILENO) ||
                !inherit(log.get(), STDERR_FILENO))
                ::_exit(127);
            ::execv(argv[0], argv.data());
            ::_exit(127);
        }
        command.reset();
        to.reset();
        return Child(child).response(from.get(), run_id, stopped);
    };
}

}  // namespace ghn::research
