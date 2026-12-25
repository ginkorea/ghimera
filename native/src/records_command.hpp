// ghimera-native run-log | originals | model-calls: what a run recorded, and a person's
// decisions about calls whose outcome is unknown. Reading changes nothing.
#pragma once
#include <ostream>
#include <string>
#include <vector>

namespace ghn {

int records_command(const std::string& command, const std::vector<std::string>& arguments, std::ostream& out, std::ostream& err);

}  // namespace ghn
