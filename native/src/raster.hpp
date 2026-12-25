// Pictures as pixels: what a file really is, read from its own header, and PNG written without a library.
#pragma once
#include <optional>
#include <string>

namespace ghn::docs {

struct Picture {
    int width = 0, height = 0;
    std::string rgb;  // three bytes a pixel, row by row
};

std::string png(const Picture& picture);
Picture cut(const Picture& picture, int left, int top, int right, int bottom);
Picture turned(const Picture& picture, int degrees);  // clockwise, by 90, 180 or 270

struct PictureHeader {
    std::string type;  // image/png, image/jpeg or image/webp
    long long width = 0, height = 0;
    bool animated = false;
};
// From the first bytes of the file; nothing when it is none of the three, or is cut off.
std::optional<PictureHeader> picture_header(const std::string& bytes);

}  // namespace ghn::docs
