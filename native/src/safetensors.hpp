#pragma once
#include "rerank.hpp"

namespace ghn::corpus {
// One unpadded query/passage pair. The classifier owns no files after loading.
struct Classifier {
    virtual ~Classifier() = default;
    virtual void validate(uint32_t max_id, const std::vector<int64_t>& types) const = 0;
    virtual double logit(const std::vector<int64_t>& ids, const std::vector<int64_t>& types) const = 0;
};
std::unique_ptr<Classifier> load_classifier(const RerankPolicy& policy);
}  // namespace ghn::corpus
