#pragma once

#include "gzip_stream.hpp"
#include "private_store.hpp"
#include "util.hpp"

#include <filesystem>

namespace ghn::ops {

// A private backup only. The independent recipient contract never transports
// state, grants or the recovery archive.
struct ArchiveProof {
    std::string tree_sha256;
    long long bytes = 0, files = 0, stored = 0, allocated = 0, restore_bytes = 0;
};

class ArchiveWriter {
public:
    explicit ArchiveWriter(const std::filesystem::path& stage);
    void enter(const std::string& name);
    void leave();
    std::string file(const std::string& name, std::FILE* input, long long bytes);
    std::string finish();

private:
    std::filesystem::path stage_;
    Sha256 digest_;
    File file_;
    GzipWriter gzip_;
    size_t depth_ = 0;
};

// Pass an empty destination for verification. Restoration writes only into
// the existing private, unpublished staging directory.
ArchiveProof read_archive(const std::filesystem::path& archive, const std::string& expected,
                          const std::filesystem::path& stage = {});
}  // namespace ghn::ops
