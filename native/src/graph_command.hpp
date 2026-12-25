// ghimera-native graph: a person's way into a kept graph. It checks the files, shows names and open questions,
// and adds a person's decision that names are one, or are not.
#pragma once
#include <ostream>
#include <string>
#include <vector>

namespace ghn {

extern const char* const kGraphUsage;
int graph_command(const std::vector<std::string>& arguments, std::ostream& out);

}  // namespace ghn
