#pragma once

#include "publication_queue.hpp"

namespace ghn {
struct Spec;
struct SinkConfig;
}  // namespace ghn

namespace ghn::publication {

Policy open(const std::string& path, const std::string& state, const std::string& out);
std::string bind(SinkConfig&, const Policy&, State&, const Spec&, bool request);
std::optional<Manifest> pinned(const Policy*, const std::string& pin, const std::string& source,
                               const json::Value& first_item, bool mission);
void preflight(const Policy&, const std::string& mode, const Spec&, bool raw_store);
}  // namespace ghn::publication
