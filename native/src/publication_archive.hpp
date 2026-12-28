#pragma once

#include "publication_codec.hpp"
#include "publication_queue.hpp"

namespace ghn::publication {

// A seal commits to an ordered contiguous interval of one approved v1 stream.
// Original objects and immutable completions remain at their v1 keys.
struct Seal {
    std::string encoding, producer, installation, destination, approval, format, sha256;
    long long first = 0, bytes = 0, expanded = 0, rows = 0;
    std::vector<std::string> manifests;

    std::string table_key() const;
    std::string wire() const;
    std::string id() const;
    static Seal parse(const std::string& wire, const std::string& trusted_digest);
    void check(const Ticket&, size_t index) const;
};

struct Packed {
    Seal seal;
    std::string table;
};

std::string seal_key(const std::string& digest);
Packed pack_archive(const Policy&, const std::vector<Ticket>&);
void confirm_archive(const Policy&, const Seal&, const std::vector<Ticket>&);
json::Value read_archive(const std::filesystem::path& stream, const std::string& digest,
                         const std::filesystem::path& restore = {});
}  // namespace ghn::publication
