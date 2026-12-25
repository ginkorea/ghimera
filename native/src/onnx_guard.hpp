#pragma once
#include <string>

namespace ghn {
// Inspect all nested graphs, constants, sparse tensors and functions before ONNX Runtime
// can resolve a reference to any weights outside the bytes the operator approved.
void require_standalone_model(const std::string& bytes, long long max_depth, long long max_messages);
}  // namespace ghn
