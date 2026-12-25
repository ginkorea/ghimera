#include "sealed.hpp"

#include <link.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/time.h>

#include <filesystem>
#include <iostream>
#include <new>
#include <set>
#include <stdexcept>

#include "util.hpp"

namespace ghn {

std::vector<std::string> sealed_command(const std::string& bubblewrap, const std::vector<std::string>& arguments, const SealedView& view) {
    namespace fs = std::filesystem;
#ifdef GHN_SEALED_TEST_BINARY
    const auto program = fs::canonical(GHN_SEALED_TEST_BINARY).string();
#else
    const auto program = fs::canonical("/proc/self/exe").string();
#endif
    std::vector<std::string> command{bubblewrap, "--unshare-all", "--die-with-parent", "--new-session", "--cap-drop", "ALL", "--clearenv", "--setenv", "LANG", "C.UTF-8"};
    // Every library this process runs with, at the place the loader finds it.
    std::set<std::string> files;
    ::dl_iterate_phdr([](dl_phdr_info* info, size_t, void* to) {
        if (info->dlpi_name && info->dlpi_name[0] == '/') static_cast<std::set<std::string>*>(to)->insert(info->dlpi_name);
        return 0;
    }, &files);
    std::set<std::string> folders;
    for (const auto& file : files) folders.insert(fs::path(file).parent_path().string());
    files.insert(program);
    files.insert(view.files.begin(), view.files.end());
    if (view.system) {
        command.insert(command.end(), {"--dir", "/tmp"});
        for (const char* shown : {"/usr", "/lib", "/lib64", "/etc/ld.so.cache"}) {
            command.insert(command.end(), {"--ro-bind-try", shown, shown});
            std::erase_if(files, [&](const auto& file) { return starts_with(file, std::string(shown) + "/"); });
        }
    } else command.insert(command.end(), {"--setenv", "LD_LIBRARY_PATH", join({folders.begin(), folders.end()}, ":")});
    for (const char* data : {"/usr/share/zoneinfo", "/etc/localtime"}) if (fs::exists(data)) files.insert(data);
    for (const auto& file : files) command.insert(command.end(), {"--ro-bind", file, file});
    for (const auto& [name, value] : view.environment) command.insert(command.end(), {"--setenv", name, value});
    command.insert(command.end(), {"--remount-ro", "/", "--chdir", "/", "--", program});
    command.insert(command.end(), arguments.begin(), arguments.end());
    return command;
}

namespace {

void limit(int what, rlim_t most) {
    const rlimit bound{most, most};
    if (::setrlimit(what, &bound) != 0) throw std::runtime_error("cannot limit the locked-down process");
}

// The next answer's share of processor time; the soft limit ends the process, and only wall time bounds the whole.
void allow_time(int seconds) {
    rusage used{};
    ::getrusage(RUSAGE_SELF, &used);
    rlimit bound{};
    ::getrlimit(RLIMIT_CPU, &bound);
    bound.rlim_cur = static_cast<rlim_t>(used.ru_utime.tv_sec + used.ru_stime.tv_sec + 1 + seconds);
    if (::setrlimit(RLIMIT_CPU, &bound) != 0) throw std::runtime_error("cannot limit the locked-down process");
}

}  // namespace

int serve_sealed(const SealLimits& limits, const std::vector<std::string>& ops,
                 const std::function<json::Value(const std::string&, const json::Value&)>& answer) {
    ::prctl(PR_SET_DUMPABLE, 0);
    ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    limit(RLIMIT_AS, static_cast<rlim_t>(limits.memory_mib) << 20);
    limit(RLIMIT_FSIZE, 0);
    limit(RLIMIT_CORE, 0);
    limit(RLIMIT_NOFILE, 64);
    int left = limits.answers;
    for (std::string line; left > 0 && std::getline(std::cin, line);) {
        auto out = json::Value::object();
        std::string id;
        try {
            allow_time(limits.cpu_seconds);
            const auto request = json::parse(line);
            id = request.str("id");
            if (const auto op = request.str("op"); op == "hello") out.set("ops", json::Array(ops.begin(), ops.end()));
            else {
                out = answer(op, request);
                if (--left == 0) out.set("last", true);
            }
            out.set("ok", true);
        } catch (const std::bad_alloc&) {
            out = json::Value::object();
            out.set("code", "it needs more than " + std::to_string(limits.memory_mib) + " MiB of memory");
        } catch (const std::exception& e) {
            out = json::Value::object();
            out.set("code", std::string(e.what()));
        }
        if (!out.has("ok")) out.set("ok", false);
        out.set("schema", "ghimera.worker/1");
        out.set("id", id);
        std::cout << json::dump(out) << "\n" << std::flush;
    }
    return 0;
}

}  // namespace ghn
