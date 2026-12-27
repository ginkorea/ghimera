#pragma once

#include "publication_queue.hpp"

namespace ghn::publication {
json::Value preview(Ledger&, const std::filesystem::path& out, const std::filesystem::path& prior,
                    const Policy* publishing, const std::filesystem::path& watch_out = {});
json::Value transfer(const Policy&, const std::string& source, const std::string& review);
}  // namespace ghn::publication
