// This same program as a locked-down child for what strangers wrote: in bubblewrap it has no network,
// no other process, no file but the libraries it needs, none of our environment, and limits on its
// memory and time. It answers ghimera.worker/1, so `Worker` starts it, times it and kills it.
#pragma once
#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"

namespace ghn {

struct SealLimits {
    long long memory_mib = 1024;  // address space
    int cpu_seconds = 20;         // for one answer
    int answers = 100;            // then the process ends and a fresh one takes its place
};

// What else the child sees, for one that loads libraries by name: files of its own, and with `system` the
// machine's libraries, all to read only.
struct SealedView {
    bool system = false;
    std::set<std::string> files;
    std::vector<std::pair<std::string, std::string>> environment;
};
// The command for `Worker`: this program with `arguments`, in the sandbox.
std::vector<std::string> sealed_command(const std::string& bubblewrap, const std::vector<std::string>& arguments, const SealedView& view = {});
// The child's side: takes the limits on itself and answers requests until its input ends. What `answer`
// throws goes back as the reason.
int serve_sealed(const SealLimits& limits, const std::vector<std::string>& ops,
                 const std::function<json::Value(const std::string& op, const json::Value& request)>& answer);

}  // namespace ghn
