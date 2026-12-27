// `ghimera-native try FILE`: read a few pages of a site file, live or saved, and say in plain words
// what it would collect and what is missing. Nothing is stored or delivered.
#pragma once
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

namespace ghn {

// What the trial of one site came to.
struct SiteTrial {
    std::string site_id;
    size_t items = 0, threads = 0, comments = 0, undated = 0;
    std::string oldest{}, newest{};                    // dates of what was read, "" when none has one
    std::vector<std::pair<std::string, int>> refused{};  // why, in words, and how often
    std::vector<std::string> look{};                 // what else needs a look
};

// The process exit code: 0 something was collected and nothing needs a look, 1 something does, 2 the file is not usable.
int try_command(const std::vector<std::string>& arguments, std::ostream& out, std::vector<SiteTrial>* trials = nullptr);

}  // namespace ghn
