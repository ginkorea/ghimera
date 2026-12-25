#pragma once
#include <memory>

#include "page_models.hpp"

namespace ghn::docs {

// Empty in lightweight builds. A runner owns its sessions for exactly one document.
std::string inference_version();
std::unique_ptr<ModelRunner> page_runner(const json::Value& pins, int threads);

}  // namespace ghn::docs
