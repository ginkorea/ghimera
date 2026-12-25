#include "document_helper.hpp"

#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <memory>

#include "docx.hpp"
#include "ocr.hpp"
#include "pdfium.hpp"
#include "page_inference.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "sealed.hpp"
#include "worker.hpp"

namespace ghn::docs {
namespace {

using ai::fields;

double real(const json::Value& from, const char* key) {
    const auto* v = from.find(key);
    if (!v || !v->is_number()) throw DocumentError(std::string("the request has no ") + key);
    return v->as_number();
}
long long whole(const json::Value& from, const char* key) { return static_cast<long long>(real(from, key)); }

const json::Value& part(const json::Value& from, const char* key) {
    const auto* v = from.find(key);
    if (!v) throw DocumentError(std::string("the request has no ") + key);
    return *v;
}

std::string body_of(const json::Value& request) {
    auto body = record::unpack_standard(part(request, "body_b64").as_string());
    if (body.empty()) throw DocumentError("the file is empty");
    return body;
}

std::vector<std::string> texts(const json::Value& list) {
    std::vector<std::string> out;
    for (const auto& one : list.as_array()) out.push_back(one.as_string());
    return out;
}

class Engines {
public:
    explicit Engines(const HelperOptions& options) : options_(options) {}
    const Pdfium& pdfium() {
        if (options_.pdfium.empty()) throw DocumentError("no pdfium_library is named, so PDF files are not read here");
        if (!pdfium_) pdfium_ = std::make_unique<Pdfium>(options_.pdfium);
        return *pdfium_;
    }
    const Tesseract& tesseract() {
        if (options_.tesseract.empty()) throw DocumentError("no tesseract_library is named, so pictures are not read here");
        if (!tesseract_) tesseract_ = std::make_unique<Tesseract>(options_.tesseract, options_.tessdata);
        return *tesseract_;
    }

private:
    const HelperOptions& options_;
    std::unique_ptr<Pdfium> pdfium_;
    std::unique_ptr<Tesseract> tesseract_;
};

std::unique_ptr<Pdf> open_pdf(Engines& engines, const std::string& body, long long max_pages) {
    if (!body.starts_with("%PDF-")) throw DocumentError("the file does not begin as a PDF does");
    auto pdf = std::make_unique<Pdf>(engines.pdfium(), body);
    if (pdf->pages() < 1 || pdf->pages() > max_pages) throw DocumentError("the PDF has " + std::to_string(pdf->pages()) + " pages, over max_pages");
    return pdf;
}

// Parts of a page that are pictures, where text may be drawn and not written.
std::vector<Box> scanned_parts(const PageContent& page) {
    const Box all{0, 0, page.width, page.height};
    std::vector<Box> parts;
    double covered = 0;
    for (auto box : page.images) {
        box = {std::max(0.0, box.left), std::max(0.0, box.top), std::min(page.width, box.right), std::min(page.height, box.bottom)};
        for (size_t i = 0; i < parts.size();) {  // strips of one scan are one part
            if (box.left <= parts[i].right + 2 && parts[i].left <= box.right + 2 && box.top <= parts[i].bottom + 2 && parts[i].top <= box.bottom + 2) {
                box.add(parts[i]);
                parts.erase(parts.begin() + static_cast<long>(i));
                i = 0;
            } else ++i;
        }
        if (box.area() > 0) parts.push_back(box);
    }
    for (const auto& box : parts) covered += box.area();
    if (covered > 0.75 * all.area()) return {all};
    std::erase_if(parts, [&](const auto& box) { return box.area() < 0.05 * all.area(); });
    return parts;
}

json::Value read_document(Engines& engines, const json::Value& request) {
    const auto body = body_of(request);
    const auto& limits = part(request, "limits");
    Tree tree;
    if (request.str("kind") == "docx") {
        tree = read_docx(body, {whole(limits, "max_archive_entries"), whole(limits, "max_expanded_bytes"), real(limits, "max_compression_ratio")});
    } else {
        const auto pdf = open_pdf(engines, body, whole(limits, "max_pages"));
        const auto* scans = request.find("ocr");
        ScanRules rules;
        if (scans && !scans->is_null()) {
            rules.languages = texts(part(*scans, "languages"));
            rules.segmentation = static_cast<int>(whole(*scans, "page_segmentation"));
            rules.turn = scans->str("orientation") == "detect";
            rules.least_turn_confidence = real(*scans, "minimum_orientation_confidence");
            rules.replace = scans->str("mode") == "full_page";
            rules.scale = real(*scans, "scale");
        }
        PageModels models;
        std::unique_ptr<ModelRunner> runner;
        if (const auto* config = request.find("page_models")) {
            const auto& files = part(request, "files");
            std::vector<std::string> pins;
            for (const auto& pin : files.as_array()) pins.push_back(pin.str("path"));
            models = read_page_models(*config, pins, "documents.page_models");
            runner = page_runner(files, static_cast<int>(whole(request, "cpu_threads")));
        }
        const bool regional = !rules.languages.empty() && scans->str("mode").ends_with("layout_regions");
        std::vector<PageContent> pages;
        for (int i = 0; i < pdf->pages(); ++i) {
            auto page = pdf->content(i);
            const auto draw = [&](double scale) { return pdf->draw(i, scale, whole(limits, "max_pixels_per_page")); };
            const auto scan = [&] {
                if (rules.languages.empty()) return;
                const auto parts = regional ? text_regions(page, scans->str("mode") == "pdf_aware_layout_regions") :
                                   rules.replace ? std::vector<Box>{{0, 0, page.width, page.height}} : scanned_parts(page);
                std::vector<Piece> read;
                if (!parts.empty()) {
                    const auto drawn = draw(rules.scale);
                    for (const auto& area : parts) {
                        const auto pixel = [&](double at, int most) { return std::clamp(static_cast<int>(std::lround(at * rules.scale)), 0, most); };
                        const int left = pixel(area.left, drawn.width), top = pixel(area.top, drawn.height), right = pixel(area.right, drawn.width), bottom = pixel(area.bottom, drawn.height);
                        if (right - left < 8 || bottom - top < 8) continue;
                        for (auto& piece : engines.tesseract().scan(cut(drawn, left, top, right, bottom), {left / rules.scale, top / rules.scale, 0, 0}, rules, parts.size() == 1 && area.area() == page.width * page.height ? &page.turn : nullptr)) read.push_back(std::move(piece));
                    }
                }
                join_ocr(page, std::move(read), rules.replace);
            };
            if (!regional) scan();
            if (runner) apply_models(page, models, *runner, draw, [&] { if (regional) scan(); });
            pages.push_back(std::move(page));
        }
        tree = lay_out(std::move(pages), read_order(part(request, "reading_order"), "reading_order"));
    }
    const auto reading = finish(tree, part(request, "source_sha256").as_string(), part(request, "final_url").as_string(), whole(limits, "max_text_chars"), whole(limits, "max_links"));
    json::Array links;
    for (const auto& link : reading.links) links.push_back(link.record);
    return fields({{"title", reading.title}, {"text", reading.text}, {"titled", reading.titled}, {"pages", reading.pages}, {"tables", reading.tables}, {"layout", reading.layout},
                   {"references", links}, {"omitted_links", reading.omitted_links}});
}

json::Value pdf_text(Engines& engines, const json::Value& request) {
    const auto body = body_of(request);
    const Pdf pdf(engines.pdfium(), body);
    std::vector<std::string> links;
    const auto text = pdf.plain_text(links);
    return fields({{"text", text}, {"links", ai::strings(links)}});
}

json::Value drawn(const Picture& picture, const json::Value& limits, const char* bound) {
    const auto file = png(picture);
    if (static_cast<long long>(file.size()) > whole(limits, bound)) throw DocumentError(std::string("a picture drawn from the PDF is over ") + bound);
    return fields({{"width", picture.width}, {"height", picture.height}, {"sha256", sha256_hex(file)}, {"png", base64_encode(file)}});
}

// Pages from `first` on, as many as fit one answer; the caller asks again for the rest.
json::Value draw_pages(Engines& engines, const json::Value& request) {
    const auto body = body_of(request);
    const auto& limits = part(request, "limits");
    const auto pdf = open_pdf(engines, body, whole(limits, "max_pages"));
    auto pages = json::Value::array();
    size_t held = 0;
    for (auto i = static_cast<int>(whole(request, "first")); i < pdf->pages(); ++i) {
        auto page = drawn(pdf->draw(i, real(limits, "scale"), whole(limits, "max_pixels_per_page")), limits, "max_image_bytes");
        held += page.find("png")->as_string().size();
        if (pages.size() && held > (40u << 20)) break;
        page.set("page_index", i);
        pages.push(std::move(page));
    }
    return fields({{"page_count", pdf->pages()}, {"pages", pages}});
}

json::Value cut_figures(Engines& engines, const json::Value& request) {
    const auto body = body_of(request);
    const auto& limits = part(request, "limits");
    const auto pdf = open_pdf(engines, body, whole(limits, "max_pages"));
    auto out = json::Value::array();
    for (const auto& one : part(request, "figures").as_array()) {
        const auto index = whole(one, "page_index");
        if (index < 0 || index >= pdf->pages()) throw DocumentError("a figure is on a page the PDF does not have");
        const auto page = pdf->draw(static_cast<int>(index), real(limits, "scale"), whole(limits, "max_pixels_per_page"));
        const auto whole_page = png(page);
        if (static_cast<long long>(whole_page.size()) > whole(limits, "max_image_bytes")) throw DocumentError("a picture drawn from the PDF is over max_image_bytes");
        const auto& region = part(one, "region");
        const int left = static_cast<int>(std::floor(real(region, "left") * page.width)), top = static_cast<int>(std::floor(real(region, "top") * page.height)),
                  right = static_cast<int>(std::ceil(real(region, "right") * page.width)), bottom = static_cast<int>(std::ceil(real(region, "bottom") * page.height));
        if (static_cast<long long>(right - left) * (bottom - top) > whole(limits, "max_crop_pixels")) throw DocumentError("a figure is over max_crop_pixels");
        auto figure = drawn(cut(page, left, top, right, bottom), limits, "max_crop_bytes");
        figure.set("page_image_sha256", sha256_hex(whole_page));
        out.push(std::move(figure));
    }
    return fields({{"figures", out}});
}

json::Value read_picture(Engines& engines, const json::Value& request) {
    const auto body = body_of(request);
    const auto& limits = part(request, "limits");
    const auto header = check_picture(body, limits);
    const auto picture = engines.tesseract().decode(body);
    if (picture.width != header.width || picture.height != header.height) throw DocumentError("the picture's size is not what its header says");
    auto out = fields({{"media_type", header.type}, {"width", header.width}, {"height", header.height}, {"spans", json::Array{}}});
    if (const auto* languages = request.find("languages")) {
        auto spans = json::Value::array();
        for (const auto& word : engines.tesseract().read(picture, texts(*languages), static_cast<int>(whole(request, "page_segmentation")), Tesseract::Level::word))
            spans.push(fields({{"text", word.text}, {"confidence", word.confidence},
                               {"region", fields({{"left", word.box.left / picture.width}, {"top", word.box.top / picture.height}, {"right", std::min(1.0, word.box.right / picture.width)},
                                                  {"bottom", std::min(1.0, word.box.bottom / picture.height)}})}}));
        out.set("spans", spans);
    }
    return out;
}

json::Value answer(Engines& engines, const std::string& op, const json::Value& request) {
    if (op == "read_document") return read_document(engines, request);
    if (op == "pdf_text") return pdf_text(engines, request);
    if (op == "draw_pages") return draw_pages(engines, request);
    if (op == "cut_figures") return cut_figures(engines, request);
    if (op == "read_picture") return read_picture(engines, request);
    throw DocumentError("unknown operation");
}

}  // namespace

PictureHeader check_picture(const std::string& bytes, const json::Value& limits) {
    if (static_cast<long long>(bytes.size()) > whole(limits, "max_image_bytes"))
        throw DocumentError("input bound max_image_bytes exceeded: " + std::to_string(bytes.size()) + " over limit " + std::to_string(whole(limits, "max_image_bytes")));
    const auto header = picture_header(bytes);
    if (!header) throw DocumentError("the file is no PNG, JPEG or WebP picture");
    // Each side is below 2^31, so the product fits.
    if (header->width * header->height > whole(limits, "max_pixels"))
        throw DocumentError("input bound max_pixels exceeded: " + std::to_string(header->width * header->height) + " over limit " + std::to_string(whole(limits, "max_pixels")));
    const auto types = texts(part(limits, "image_types"));
    if (std::find(types.begin(), types.end(), header->type) == types.end()) throw DocumentError("a picture of type " + header->type + " is not wanted here");
    if (header->width < whole(limits, "min_width") || header->height < whole(limits, "min_height")) throw DocumentError("the picture is smaller than min_width and min_height");
    if (header->animated) throw DocumentError("the picture is animated");
    return *header;
}

json::Value help(const HelperOptions& options, const std::string& op, const json::Value& request) {
    Engines engines(options);
    return answer(engines, op, request);
}

int document_helper(const std::vector<std::string>& arguments, const std::function<json::Value(const std::string& op)>& more) {
    HelperOptions options;
    SealLimits limits;
    for (size_t i = 0; i + 1 < arguments.size(); i += 2) {
        const auto &name = arguments[i], &value = arguments[i + 1];
        if (name == "--pdfium") options.pdfium = value;
        else if (name == "--tesseract") options.tesseract = value;
        else if (name == "--tessdata") options.tessdata = value;
        else if (name == "--memory-mb") limits.memory_mib = std::stoll(value);
        else if (name == "--cpu-seconds") limits.cpu_seconds = std::stoi(value);
        else return 2;
    }
    // What the libraries print about a stranger's file goes nowhere: to a file that may not grow.
    ::signal(SIGXFSZ, SIG_IGN);
    if (const int nowhere = ::memfd_create("nowhere", MFD_CLOEXEC); nowhere >= 0) ::dup2(nowhere, STDERR_FILENO);
    Engines engines(options);
    return serve_sealed(limits, {"hello", "read_document", "pdf_text", "draw_pages", "cut_figures", "read_picture"}, [&](const std::string& op, const json::Value& request) {
        try {
            auto result = more ? more(op) : json::Value();
            return result.is_null() ? answer(engines, op, request) : result;
        } catch (const DocumentError&) {
            throw;
        } catch (const std::bad_alloc&) {
            throw DocumentError("the file needs more memory than max_memory_mb");
        } catch (const std::exception&) {  // what the file did wrong is said in our own words; anything unforeseen gives no detail away
            throw DocumentError("the file cannot be read");
        }
    });
}

}  // namespace ghn::docs
