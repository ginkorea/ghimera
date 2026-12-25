// `ghimera-native golive CONFIG`: put a watch file into the folder a running `serve --specs` reads,
// and the decision it needs into the file `--reload-decisions` reads. Each file is replaced in one
// step, what was there is kept beside it, and the collector itself is never touched. With --api the
// watch is also handed to a running `ghimera-native api`, and the files are put back when it refuses.
#pragma once
#include <iosfwd>
#include <string>
#include <vector>

namespace ghn {

// The process exit code: 0 done (or nothing to do), 1 refused, 2 not usable as asked.
int golive_command(const std::vector<std::string>& arguments, std::ostream& out);

}  // namespace ghn
