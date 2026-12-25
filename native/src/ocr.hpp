// Words in pictures through Tesseract, and picture files decoded by Leptonica, which Tesseract brings
// with it. A setting names the library file and the folder of language files; nothing is downloaded and
// no system folder is looked in. Everything here runs in the locked-down helper process.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "pdf_layout.hpp"
#include "raster.hpp"

namespace ghn::docs {

struct OcrText {
    std::string text;
    double confidence = 0;  // 0 to 100
    Box box;                // pixels
};

struct ScanRules {  // how the pages of a PDF are read by OCR
    std::vector<std::string> languages;
    int segmentation = 3;
    bool turn = false;                // find out which way up a page is, and turn it
    double least_turn_confidence = 15;
    bool replace = false;             // "full_page": in place of the PDF's own text, not beside it
    double scale = 3;                 // pixels a point
};

class Tesseract {
public:
    Tesseract(const std::string& library, std::string tessdata);  // throws DocumentError when it cannot be used
    ~Tesseract();
    Tesseract(const Tesseract&) = delete;
    Tesseract& operator=(const Tesseract&) = delete;

    std::string version() const;
    Picture decode(const std::string& bytes) const;
    enum class Level { line = 2, word = 3 };
    std::vector<OcrText> read(const Picture& picture, const std::vector<std::string>& languages, int segmentation, Level level) const;
    int degrees_to_turn(const Picture& picture, double least_confidence) const;  // clockwise, to stand upright
    // The lines of one part of a page, in points of the page. `area` is where `picture` stands on it.
    // `turned`, when given, is told how far the part was turned to stand upright.
    std::vector<Piece> scan(const Picture& picture, const Box& area, const ScanRules& rules, int* turned = nullptr) const;

private:
    struct Api;
    struct Session;
    std::unique_ptr<Api> api_;
    std::string tessdata_;
};

}  // namespace ghn::docs
