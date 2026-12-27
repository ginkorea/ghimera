#pragma once

#include "runner.hpp"

#include <cstdint>
#include <list>
#include <mutex>

namespace ghn::artifacts {
struct PinnedInput {
    RawBody original;
    std::string etag, acquired_at, expanded;
    static constexpr size_t stride = 256;
    std::vector<uint32_t> offsets;

    size_t charge() const;
    void index_lines();
};

// A service-local working set for verified windows. Occupied entries cannot
// be evicted while a parser is reading them. Missing entries require a full GET.
class InputCache {
public:
    static constexpr size_t limit = 8 * 1024 * 1024;
    std::shared_ptr<const PinnedInput> find(const std::string& key);
    void discard(const std::string& key);
    void store(const std::string& key, std::shared_ptr<const PinnedInput> input);

private:
    struct Entry {
        std::string key;
        std::shared_ptr<const PinnedInput> input;
    };
    std::mutex mutex_;
    size_t used_ = 0;
    std::list<Entry> entries_;
};

bool reusable_validator(const Response& r);
}  // namespace ghn::artifacts
