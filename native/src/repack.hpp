#pragma once

#include <filesystem>
#include <string>

#include "json.hpp"
#include "private_store.hpp"

namespace ghn::ops {

// An offline encoding change always produces a second installation. Only
// completed studies with a receipt and journal summary are eligible.
class Repack {
public:
    Repack(std::filesystem::path root, const std::string& codec);
    void measure(const std::filesystem::path& file, long long bytes);
    void review(const std::filesystem::path& target, const std::string& source_digest, json::Value& report);
    std::filesystem::path begin();
    bool published() const { return published_; }
    void copy(const std::filesystem::path& input, const std::filesystem::path& output, const std::string& hash, int fd,
              long long length);
    void publish(json::Value& report);

private:
    bool convert(const std::filesystem::path& file) const;
    std::filesystem::path root_, target_, work_;
    std::string codec_;
    Descriptor lock_;
    bool published_ = false;
    long long changed_ = 0, source_bytes_ = 0, output_bytes_ = 0, max_bytes_ = 0, resumed_ = 0, cloned_ = 0;
};

}  // namespace ghn::ops
