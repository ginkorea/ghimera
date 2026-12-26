#pragma once
#include "rerank.hpp"

namespace ghn::corpus {
inline constexpr char kNativeRank[] = "native_onnx_wordpiece/1";
inline constexpr char kJsonRank[] = "native_onnx_tokenizers/1";
std::unique_ptr<PassageReranker> local_reranker(const RerankPolicy& policy);
int rank_helper(const std::vector<std::string>& args);
}  // namespace ghn::corpus
