#pragma once

#include <atomic>
#include <iosfwd>
#include <string>
#include <vector>

namespace ghn::publication {
int command(const std::vector<std::string>& args, const std::atomic<bool>& stop, std::ostream& out);
}  // namespace ghn::publication
