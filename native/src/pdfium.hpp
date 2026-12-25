// PDF files through PDFium. The library is not part of this program: a setting names its file, which is
// loaded when a document is read. Everything here runs in the locked-down helper process.
#pragma once
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "pdf_layout.hpp"
#include "raster.hpp"

namespace ghn::docs {

class Pdfium {
public:
    explicit Pdfium(const std::string& library);  // throws DocumentError when it cannot be used
    ~Pdfium();
    struct Api;
    const Api& api() const { return *api_; }

private:
    std::unique_ptr<Api> api_;
};

class Pdf {
public:
    Pdf(const Pdfium& library, const std::string& bytes);  // the bytes outlive it
    ~Pdf();
    Pdf(const Pdf&) = delete;
    Pdf& operator=(const Pdf&) = delete;

    int pages() const { return pages_; }
    std::pair<double, double> size(int page) const;  // in points, as shown
    PageContent content(int page) const;
    Picture draw(int page, double scale, long long max_pixels) const;  // checked before it is drawn
    // The plain text and web links the Python worker's pdf_text gives.
    std::string plain_text(std::vector<std::string>& links) const;

private:
    std::vector<std::pair<Box, std::string>> page_links(void* page, int& budget) const;
    const Pdfium::Api& api_;
    void* document_ = nullptr;
    int pages_ = 0;
};

}  // namespace ghn::docs
