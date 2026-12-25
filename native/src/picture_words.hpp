// The words in a picture with their place and how sure each is, as a ghimera OcrResult record.
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "documents.hpp"

namespace ghn::docs {

struct WordRules {
    std::vector<std::string> languages;  // Tesseract's, all of them in tesseract_languages; none: the picture is only checked
    int segmentation = 11;
    double min_confidence = 0;
    long long max_words = 4000, max_chars = 20000;
    json::Value limits;  // max_image_bytes, max_pixels, min_width, min_height, image_types
};
// Decodes the picture in the locked-down child, so that its real type and size are known, and reads it.
// Throws DocumentError when it is refused. Words over the limits refuse it too, unless `omitted` is there to count them.
json::Value read_words(Documents& documents, const std::string& picture, const WordRules& rules, const std::function<bool()>& cancelled = {}, long long* omitted = nullptr);

// The languages to read with, from the page's own: the exact route, then its first part (ja for ja-JP), then the fallback.
std::vector<std::string> ocr_languages(const json::Value& routes, const std::vector<std::string>& fallback, const std::string& language, bool shorten);

}  // namespace ghn::docs
