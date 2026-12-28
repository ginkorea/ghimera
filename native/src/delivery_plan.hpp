#pragma once

#include <map>
#include <string>

#include "sink.hpp"

namespace ghn {
struct Spec;
namespace delivery {

// Called within the activation transaction, or immediately before delivery for
// standalone runs. An existing provider binding cannot move to another watch.
bool claim_watch(State&, const Spec&);

struct Plan {
    bool limit_primary = false;
    bool check_first = false;
    bool site_receipts = false;
};

Plan configure(SinkConfig&, const Spec&, State&, int comment_cap);
std::map<std::string, SinkConfig> partitions(const Spec&, const SinkConfig&, bool resumable);

}  // namespace delivery
}  // namespace ghn
