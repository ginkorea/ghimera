#pragma once

#include <zlib.h>

#include <array>
#include <climits>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ghn {

class GzipError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Stream a single deterministic member to a bounded sink. The caller must
// finish it before syncing or publishing the file.
class GzipWriter {
public:
    using Output = std::function<void(std::string_view)>;

    explicit GzipWriter(Output output) : output_(std::move(output)) {
        if (deflateInit2(&stream_, 6, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            throw GzipError("encoder_unavailable");
        header_.os = 255;
        if (deflateSetHeader(&stream_, &header_) != Z_OK) {
            deflateEnd(&stream_);
            throw GzipError("gzip_header");
        }
    }
    GzipWriter(const GzipWriter&) = delete;
    GzipWriter& operator=(const GzipWriter&) = delete;
    ~GzipWriter() { deflateEnd(&stream_); }

    void append(std::string_view input) {
        if (!input.empty()) encode(input, Z_NO_FLUSH);
    }

    void finish() { encode({}, Z_FINISH); }

private:
    void encode(std::string_view input, int flush) {
        if (finished_ || input.size() > UINT_MAX) throw GzipError("invalid_gzip_input");
        stream_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
        stream_.avail_in = static_cast<uInt>(input.size());
        do {
            stream_.next_out = block_.data();
            stream_.avail_out = block_.size();
            const int result = deflate(&stream_, flush);
            if (result != Z_OK && result != Z_STREAM_END) throw GzipError("compression_failed");
            const auto size = block_.size() - stream_.avail_out;
            if (size) output_({reinterpret_cast<const char*>(block_.data()), size});
            if (result == Z_STREAM_END) {
                finished_ = true;
                return;
            }
        } while (flush == Z_FINISH || stream_.avail_in);
    }

    z_stream stream_{};
    gz_header header_{};
    std::array<Bytef, 65536> block_;
    Output output_;
    bool finished_ = false;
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
