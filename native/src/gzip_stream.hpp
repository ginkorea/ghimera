#pragma once

#include <zlib.h>

#include <array>
#include <climits>
#include <functional>
#include <stdexcept>
#include <string_view>

namespace ghn {

class GzipError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Decode one RFC 1952 member. Reject implicit plaintext fallback, trailing
// material and over-limit expansion before passing bytes to the consumer.
class GzipReader {
public:
    using Visit = std::function<void(std::string_view)>;

    explicit GzipReader(long long limit) : left_(limit) {
        if (inflateInit2(&stream_, MAX_WBITS + 16) != Z_OK) throw GzipError("decoder_unavailable");
    }
    GzipReader(const GzipReader&) = delete;
    GzipReader& operator=(const GzipReader&) = delete;
    ~GzipReader() { inflateEnd(&stream_); }

    void accept(std::string_view data, const Visit& visit) {
        if (consume_member(data, visit)) throw GzipError("unexpected_gzip_tail");
    }

    // A block reader can give the remaining input to a fresh decoder.
    size_t consume_member(std::string_view data, const Visit& visit) {
        if (done_) throw GzipError("unexpected_gzip_tail");
        if (data.size() > UINT_MAX) throw GzipError("input_block_limit");
        stream_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
        stream_.avail_in = static_cast<uInt>(data.size());
        while (stream_.avail_in) {
            stream_.next_out = output_.data();
            stream_.avail_out = output_.size();
            const auto rc = inflate(&stream_, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END) throw GzipError("invalid_gzip");
            const auto n = output_.size() - stream_.avail_out;
            left_ -= static_cast<long long>(n);
            if (left_ < 0) throw GzipError("expanded_limit");
            if (n) visit({reinterpret_cast<const char*>(output_.data()), n});
            if (rc == Z_STREAM_END) {
                done_ = true;
                return stream_.avail_in;
            }
        }
        return 0;
    }

    bool complete() const { return done_; }

    void finish() const {
        if (!done_) throw GzipError("incomplete_gzip");
    }

private:
    z_stream stream_{};
    std::array<Bytef, 65536> output_;
    long long left_;
    bool done_ = false;
};

}  // namespace ghn
