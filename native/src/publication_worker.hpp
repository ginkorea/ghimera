#pragma once
#include <atomic>
#include <iosfwd>

#include "publication_queue.hpp"

namespace ghn::publication {

// Recheck a completion independently. No writes to the destination.
void check_receipt(const Policy&, const Ticket&);

int work(const Policy&, const std::string& action, const std::string& id, const std::atomic<bool>& stop, std::ostream&);
}  // namespace ghn::publication
