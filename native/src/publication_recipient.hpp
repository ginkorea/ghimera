#pragma once

#include <atomic>
#include "publication_queue.hpp"

namespace ghn::publication {
void transfer(const Policy&, Ledger&, const Ticket&, const std::atomic<bool>&);
struct ArchiveRun;
std::string recipient_bytes(ArchiveRun&, const Ticket&, const std::string& key, long long limit);
void publish_archive_member(ArchiveRun&, const Ticket&, const std::string& key, const std::string& bytes);

// Restore only digest-derived names and immutable publication keys, on a private volume.
void restore_member(const std::filesystem::path& folder, const Ticket&, const std::string& key, const std::string& sha,
                    long long size, const std::function<void(const Block&)>& stream);
}  // namespace ghn::publication
