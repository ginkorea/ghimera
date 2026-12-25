#pragma once
// Text counted in characters (code points), as every offset, quote and limit in Ghimera's records is.
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace ghn {

class Chars {
public:
    explicit Chars(std::string_view text) : text_(text) {
        for (size_t i = 0; i < text.size(); ++i)
            if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) starts_.push_back(i);
        starts_.push_back(text.size());
    }
    size_t size() const { return starts_.size() - 1; }
    size_t byte(size_t character) const { return starts_[character < size() ? character : size()]; }
    size_t character(size_t byte) const {
        return static_cast<size_t>(std::lower_bound(starts_.begin(), starts_.end(), byte) - starts_.begin());
    }
    std::string slice(size_t from, size_t to) const {
        return from < to ? std::string(text_.substr(byte(from), byte(to) - byte(from))) : std::string();
    }

private:
    std::string_view text_;  // the caller keeps the text
    std::vector<size_t> starts_;
};

}  // namespace ghn
