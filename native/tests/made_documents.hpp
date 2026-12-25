// Small PDFs made by hand, and where the engines that read them are on this machine.
#pragma once
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"
#include "util.hpp"

std::string temp_dir();

namespace {

using namespace ghn;

// A PDF written by hand: each page is its content stream, with Helvetica as F1 and Helvetica-Bold as F2.
[[maybe_unused]] std::string pdf(const std::vector<std::string>& pages, const std::string& annotations = "") {
    std::vector<std::string> objects{"<< /Type /Catalog /Pages 2 0 R >>", "", "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>", "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>"};
    std::string kids;
    for (const auto& content : pages) {
        const auto page = objects.size() + 1;
        kids += std::to_string(page) + " 0 R ";
        objects.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Resources << /Font << /F1 3 0 R /F2 4 0 R >> >> /Contents " + std::to_string(page + 1) + " 0 R" +
                          (annotations.empty() ? "" : " /Annots [" + annotations + "]") + " >>");
        objects.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    }
    objects[1] = "<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pages.size()) + " >>";
    std::string out = "%PDF-1.7\n", table = "xref\n0 " + std::to_string(objects.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t i = 0; i < objects.size(); ++i) {
        char line[32];
        std::snprintf(line, sizeof line, "%010zu 00000 n \n", out.size());
        table += line;
        out += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
    }
    const auto start = out.size();
    return out + table + "trailer << /Size " + std::to_string(objects.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(start) + "\n%%EOF\n";
}

[[maybe_unused]] std::string at(double x, double y, const std::string& text, double size = 11, const char* font = "F1") {
    return "BT /" + std::string(font) + " " + std::to_string(size) + " Tf " + std::to_string(x) + " " + std::to_string(y) + " Td (" + text + ") Tj ET\n";
}

[[maybe_unused]] bool skipped(const std::string& library, const char* what) {
    if (!library.empty() && path_exists(library)) return false;
    std::cerr << "  (skipped: no " << what << " here)\n";
    return true;
}
const std::string kPdfium = GHN_PDFIUM, kTesseract = GHN_TESSERACT, kTessdata = GHN_TESSDATA;

const std::string kBwrap = "/usr/bin/bwrap";

[[maybe_unused]] json::Value settings(const std::string& more = "") {
    return toml_to_json("schema = \"ghimera.native-documents/1\"\nbubblewrap = \"" + kBwrap + "\"\nwork_directory = \"" + temp_dir() + "/helpers\"\n" +
                        (kPdfium.empty() ? "" : "pdfium_library = \"" + kPdfium + "\"\n") + more);
}

[[maybe_unused]] std::string why(const std::function<void()>& work) {
    try { work(); } catch (const std::exception& e) { return e.what(); }
    return "";
}

}  // namespace
