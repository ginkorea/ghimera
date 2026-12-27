#include "artifact_cache.hpp"
#include "util.hpp"

#include <algorithm>

namespace ghn::artifacts {
size_t PinnedInput::charge() const {
    return sizeof(PinnedInput) + original.body.capacity() + expanded.capacity() + etag.capacity() +
           original.sha256.capacity() + original.source.capacity() + original.content_type.capacity() +
           acquired_at.capacity() + offsets.capacity() * sizeof(uint32_t);
}

void PinnedInput::index_lines() {
    if (charge() > InputCache::limit) return;
    std::string_view bytes = original.body.starts_with("\x1f\x8b") ? expanded : original.body;
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.remove_prefix(3);
    size_t line = 0, pos = 0;
    while ((pos = bytes.find('\n', pos)) != bytes.npos) {
        ++pos;
        if (++line % stride == 0) offsets.push_back(static_cast<uint32_t>(pos));
    }
}

std::shared_ptr<const PinnedInput> InputCache::find(const std::string& key) {
    std::lock_guard lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->key != key) continue;
        entries_.splice(entries_.begin(), entries_, it);
        return entries_.front().input;
    }
    return {};
}

void InputCache::discard(const std::string& key) {
    std::lock_guard lock(mutex_);
    for (auto& entry : entries_)
        if (entry.key == key) entry.key.clear();
}

void InputCache::store(const std::string& key, std::shared_ptr<const PinnedInput> input) {
    if (key.empty() || input->charge() > limit) return;
    std::lock_guard lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->key != key) continue;
        if (it->input.use_count() > 1) return;
        used_ -= it->input->charge();
        entries_.erase(it);
        break;
    }
    while (entries_.size() >= 64 || used_ + input->charge() > limit) {
        auto last = std::find_if(entries_.rbegin(), entries_.rend(),
                                 [](const auto& entry) { return entry.input.use_count() == 1; });
        if (last == entries_.rend()) return;
        used_ -= last->input->charge();
        entries_.erase(std::prev(last.base()));
    }
    entries_.push_front({key, std::move(input)});
    used_ += entries_.front().input->charge();
}

bool reusable_validator(const Response& r) {
    if (!r.session.empty() || r.headers.contains("set-cookie") || r.headers.contains("vary") ||
        r.headers.contains("content-range"))
        return false;
    const auto encoding = ascii_lower(r.header("content-encoding"));
    if (!encoding.empty() && encoding != "identity") return false;
    auto multiple = 0;
    for (const auto& [key, value] : r.header_list) {
        const auto name = ascii_lower(key);
        if (name == "etag" && ++multiple > 1) return false;
        if (name == "cache-control") {
            auto directive = ascii_lower(value);
            if (directive.find("no-store") != std::string::npos || directive.find("private") != std::string::npos)
                return false;
        }
    }
    const auto policy = ascii_lower(r.header("cache-control"));
    if (policy.find("no-store") != std::string::npos || policy.find("private") != std::string::npos) return false;
    const auto tag = r.header("etag");
    return tag.size() >= 2 && tag.size() <= 512 && tag.front() == '"' && tag.back() == '"' &&
           std::all_of(tag.begin() + 1, tag.end() - 1,
                       [](unsigned char c) { return c >= 0x21 && c <= 0x7e && c != '"'; });
}
}  // namespace ghn::artifacts
