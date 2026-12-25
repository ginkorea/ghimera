#include "sse.hpp"

namespace ghn {

EventStreamBody::EventStreamBody(EventStreamWindow window, std::function<void(double)> start,
                                 std::function<void(const std::string&)> frame)
    : window_(std::move(window)), start_(std::move(start)), frame_(std::move(frame)) {}

void EventStreamBody::reset() {
    sha_ = std::make_unique<Sha256>();
    line_.clear();
    data_.clear();
    has_data_ = false;
}

void EventStreamBody::begin(double started) { start_(started); }

bool EventStreamBody::accept_line(std::string_view line) {
    if (line.ends_with('\r')) line.remove_suffix(1);
    if (line.empty()) {
        if (has_data_) {
            frame_(data_);
            data_.clear();
            has_data_ = false;
        }
        return true;
    }
    if (!line.starts_with("data:")) return true;
    line.remove_prefix(5);
    while (line.starts_with(' ')) line.remove_prefix(1);
    if (data_.size() + line.size() + has_data_ > 1024 * 1024) return false;
    if (has_data_) data_.push_back('\n');
    data_.append(line);
    has_data_ = true;
    return true;
}

bool EventStreamBody::write(std::string_view bytes) {
    if (!sha_->update(bytes)) return false;
    while (!bytes.empty()) {
        const auto newline = bytes.find('\n');
        if (newline == std::string_view::npos) {
            if (line_.size() + bytes.size() > 65536) return false;
            line_.append(bytes);
            break;
        }
        if (line_.size() + newline + 1 > 65536) return false;
        const auto part = bytes.substr(0, newline);
        if (line_.empty()) {
            if (!accept_line(part)) return false;
        } else {
            line_.append(part);
            if (!accept_line(line_)) return false;
            line_.clear();
        }
        bytes.remove_prefix(newline + 1);
    }
    return true;
}

std::string EventStreamBody::digest() { return sha_->finish(); }

}  // namespace ghn
