// `ghimera-native question`: collects pages that help answer a question. It starts from addresses a
// person gives, follows the most promising links on the hosts allowed, has an AI read each page, and
// keeps the pages and an ordered log in a folder. A run that was stopped goes on when it is asked again.
#pragma once
#include <functional>
#include <iosfwd>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "attended.hpp"
#include "collect.hpp"
#include "runner_pages.hpp"

namespace ghn::ai {

// What tests put in place of the network.
struct QuestionWorld {
    Transport* net = nullptr;
    ServiceWire* services = nullptr;
    std::function<void(double)> sleep;
    std::function<double()> clock;
    AttendedBrowser::Connect browser = {};
};
// 0: ended by itself, or stopped and can be gone on with; 1: failed; 2: the call or a file is wrong.
int question_command(const std::vector<std::string>& arguments, std::ostream& out, const std::function<bool()>& cancelled, const QuestionWorld& world = {});

}  // namespace ghn::ai
