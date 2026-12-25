#include "raster.hpp"

#include <cstdint>
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <vector>

#include <zlib.h>

namespace ghn::docs {
namespace {

void put32(std::string& out, uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>(v >> shift & 0xFF);
}

void chunk(std::string& out, const char* name, const std::string& data) {
    put32(out, static_cast<uint32_t>(data.size()));
    const auto body = name + data;
    out += body;
    put32(out, static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(body.data()), static_cast<uInt>(body.size()))));
}

long long number(const std::string& b, size_t at, int bytes, bool big) {
    long long v = 0;
    for (int i = 0; i < bytes; ++i) v |= static_cast<long long>(static_cast<unsigned char>(b[at + static_cast<size_t>(i)])) << 8 * (big ? bytes - 1 - i : i);
    return v;
}

std::optional<PictureHeader> png_header(const std::string& b) {
    if (b.size() < 33 || b.compare(12, 4, "IHDR") != 0) return std::nullopt;
    PictureHeader h{"image/png", number(b, 16, 4, true), number(b, 20, 4, true), false};
    for (size_t at = 8; at + 12 <= b.size();) {
        const auto size = number(b, at, 4, true);
        const auto name = b.substr(at + 4, 4);
        if (name == "acTL" && size >= 8 && at + 12 <= b.size()) h.animated = number(b, at + 8, 4, true) > 1;
        if (name == "IDAT" || name == "IEND") break;
        at += 12 + static_cast<size_t>(size);
    }
    return h;
}

std::optional<PictureHeader> jpeg_header(const std::string& b) {
    for (size_t at = 2; at + 9 < b.size();) {
        if (b[at] != '\xFF') return std::nullopt;
        const auto marker = static_cast<unsigned char>(b[at + 1]);
        if (marker == 0xFF) { ++at; continue; }
        if (marker >= 0xD0 && marker <= 0xD9) { at += 2; continue; }
        // A frame starts at C0..CF, but C4, C8 and CC are tables.
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) return PictureHeader{"image/jpeg", number(b, at + 7, 2, true), number(b, at + 5, 2, true), false};
        at += 2 + static_cast<size_t>(number(b, at + 2, 2, true));
    }
    return std::nullopt;
}

std::optional<PictureHeader> webp_header(const std::string& b) {
    if (b.size() < 30) return std::nullopt;
    const auto kind = b.substr(12, 4);
    if (kind == "VP8X") return PictureHeader{"image/webp", number(b, 24, 3, false) + 1, number(b, 27, 3, false) + 1, (b[20] & 2) != 0};
    if (kind == "VP8L" && b[20] == '\x2F') {
        const auto bits = number(b, 21, 4, false);
        return PictureHeader{"image/webp", (bits & 0x3FFF) + 1, (bits >> 14 & 0x3FFF) + 1, false};
    }
    if (kind == "VP8 " && b.compare(23, 3, "\x9D\x01\x2A") == 0) return PictureHeader{"image/webp", number(b, 26, 2, false) & 0x3FFF, number(b, 28, 2, false) & 0x3FFF, false};
    return std::nullopt;
}

}  // namespace

std::string png(const Picture& p) {
    const auto stride = static_cast<size_t>(p.width) * 3;
    std::string rows;
    rows.reserve((stride + 1) * static_cast<size_t>(p.height));
    for (size_t y = 0; y < static_cast<size_t>(p.height); ++y) {  // each byte as its difference from the one above
        rows += y ? '\2' : '\0';
        const char *row = p.rgb.data() + y * stride, *above = row - stride;
        if (!y) rows.append(row, stride);
        else for (size_t i = 0; i < stride; ++i) rows += static_cast<char>(row[i] - above[i]);
    }
    uLongf size = compressBound(static_cast<uLong>(rows.size()));
    std::string packed(size, '\0');
    if (compress2(reinterpret_cast<Bytef*>(packed.data()), &size, reinterpret_cast<const Bytef*>(rows.data()), static_cast<uLong>(rows.size()), 6) != Z_OK) throw std::runtime_error("cannot write a PNG");
    packed.resize(size);
    std::string out("\x89PNG\r\n\x1a\n", 8), header;
    put32(header, static_cast<uint32_t>(p.width));
    put32(header, static_cast<uint32_t>(p.height));
    header += std::string("\x08\x02\0\0\0", 5);
    chunk(out, "IHDR", header);
    chunk(out, "IDAT", packed);
    chunk(out, "IEND", "");
    return out;
}

Picture cut(const Picture& p, int left, int top, int right, int bottom) {
    if (left < 0 || top < 0 || right > p.width || bottom > p.height || left >= right || top >= bottom) throw std::invalid_argument("the cut lies outside the picture");
    Picture out{right - left, bottom - top, {}};
    for (int y = top; y < bottom; ++y) out.rgb.append(p.rgb, (static_cast<size_t>(y) * static_cast<size_t>(p.width) + static_cast<size_t>(left)) * 3, static_cast<size_t>(out.width) * 3);
    return out;
}

Picture turned(const Picture& p, int degrees) {
    if (degrees == 0) return p;
    const bool side = degrees != 180;
    Picture out{side ? p.height : p.width, side ? p.width : p.height, std::string(p.rgb.size(), '\0')};
    for (int y = 0; y < p.height; ++y)
        for (int x = 0; x < p.width; ++x) {
            const int to_x = degrees == 90 ? p.height - 1 - y : degrees == 180 ? p.width - 1 - x : y;
            const int to_y = degrees == 90 ? x : degrees == 180 ? p.height - 1 - y : p.width - 1 - x;
            std::memcpy(out.rgb.data() + (static_cast<size_t>(to_y) * static_cast<size_t>(out.width) + static_cast<size_t>(to_x)) * 3,
                        p.rgb.data() + (static_cast<size_t>(y) * static_cast<size_t>(p.width) + static_cast<size_t>(x)) * 3, 3);
        }
    return out;
}

std::optional<PictureHeader> picture_header(const std::string& b) {
    std::optional<PictureHeader> found;
    if (b.starts_with("\x89PNG\r\n\x1a\n")) found = png_header(b);
    else if (b.starts_with("\xFF\xD8\xFF")) found = jpeg_header(b);
    else if (b.starts_with("RIFF") && b.compare(8, 4, "WEBP") == 0) found = webp_header(b);
    if (found && (found->width < 1 || found->height < 1)) found.reset();
    return found;
}

}  // namespace ghn::docs
