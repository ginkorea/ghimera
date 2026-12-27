#pragma once
#include "util.hpp"
#include <algorithm>

namespace ghn::artifacts {
// A checkpoint can be verified in bounded memory without serializing library hash state.
inline std::string extend_prefix(const std::string& prior, const std::string& bytes) {
    return sha256_hex(prior + sha256_hex(bytes));
}
inline std::string transfer_prefix(std::FILE* file, long long size, long long chunk) {
    if (chunk < 256 || chunk > 8388608 || size <= 0 || size > 536870912 || size % chunk)
        throw std::runtime_error("invalid transfer boundary");
    std::string prefix;
    for (long long pos = 0; pos < size; pos += chunk)
        prefix = extend_prefix(prefix, read_file_at(file, pos, chunk));
    return prefix;
}
}  // namespace ghn::artifacts
