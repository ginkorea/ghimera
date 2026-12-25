// The locked-down child process that opens files from strangers: PDF, Word and pictures. It is this same
// program, started by `Documents` in bubblewrap with no network and no files but the libraries it needs.
// It speaks ghimera.worker/1 on its standard input and output, like the Python worker.
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "json.hpp"
#include "raster.hpp"

namespace ghn::docs {

struct HelperOptions {
    std::string pdfium, tesseract, tessdata;
};

// What a picture file is by its own header, checked against max_image_bytes, max_pixels, min_width,
// min_height and image_types before anything is decoded; throws DocumentError.
PictureHeader check_picture(const std::string& bytes, const json::Value& limits);

// One request answered, as the child does it; throws DocumentError.
json::Value help(const HelperOptions& options, const std::string& op, const json::Value& request);

// `ghimera-native document-helper ...`: reads requests until its input ends. `more` answers operations
// of the caller's own, and gives null for those it does not know.
int document_helper(const std::vector<std::string>& arguments, const std::function<json::Value(const std::string& op)>& more = {});

}  // namespace ghn::docs
