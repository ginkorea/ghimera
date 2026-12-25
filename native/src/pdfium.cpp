#include "pdfium.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "util.hpp"

namespace ghn::docs {

// PDFium's public C interface, as far as it is used here. Handles are opaque pointers.
struct Pdfium::Api {
    struct Rect { float left, top, right, bottom; };
    struct Matrix { float a, b, c, d, e, f; };
    using P = void*;
    void* handle = nullptr;
#define GHN_PDFIUM(X) \
    X(void, FPDF_InitLibrary, ()) X(void, FPDF_DestroyLibrary, ()) X(P, FPDF_LoadMemDocument64, (const void*, size_t, const char*)) X(unsigned long, FPDF_GetLastError, ()) \
    X(void, FPDF_CloseDocument, (P)) X(int, FPDF_GetPageCount, (P)) X(P, FPDF_LoadPage, (P, int)) X(void, FPDF_ClosePage, (P)) X(float, FPDF_GetPageWidthF, (P)) X(float, FPDF_GetPageHeightF, (P)) \
    X(int, FPDF_PageToDevice, (P, int, int, int, int, int, double, double, int*, int*)) \
    X(P, FPDFText_LoadPage, (P)) X(void, FPDFText_ClosePage, (P)) X(int, FPDFText_CountChars, (P)) X(unsigned, FPDFText_GetUnicode, (P, int)) X(int, FPDFText_IsGenerated, (P, int)) \
    X(int, FPDFText_IsHyphen, (P, int)) X(int, FPDFText_GetFontWeight, (P, int)) X(int, FPDFText_GetCharBox, (P, int, double*, double*, double*, double*)) \
    X(int, FPDFText_GetLooseCharBox, (P, int, Rect*)) X(int, FPDFText_GetText, (P, int, int, unsigned short*)) \
    X(int, FPDFPage_CountObjects, (P)) X(P, FPDFPage_GetObject, (P, int)) X(int, FPDFPageObj_GetType, (P)) X(int, FPDFPageObj_GetBounds, (P, float*, float*, float*, float*)) \
    X(int, FPDFPageObj_GetMatrix, (P, Matrix*)) X(int, FPDFFormObj_CountObjects, (P)) X(P, FPDFFormObj_GetObject, (P, unsigned long)) \
    X(int, FPDFPath_CountSegments, (P)) X(P, FPDFPath_GetPathSegment, (P, int)) X(int, FPDFPath_GetDrawMode, (P, int*, int*)) X(int, FPDFPathSegment_GetPoint, (P, float*, float*)) \
    X(int, FPDFPathSegment_GetType, (P)) X(int, FPDFPathSegment_GetClose, (P)) \
    X(P, FPDFBitmap_CreateEx, (int, int, int, void*, int)) X(int, FPDFBitmap_FillRect, (P, int, int, int, int, unsigned long)) X(void, FPDFBitmap_Destroy, (P)) \
    X(void, FPDF_RenderPageBitmap, (P, P, int, int, int, int, int, int)) \
    X(int, FPDFLink_Enumerate, (P, int*, P*)) X(P, FPDFLink_GetAction, (P)) X(int, FPDFLink_GetAnnotRect, (P, Rect*)) X(unsigned long, FPDFAction_GetType, (P)) \
    X(unsigned long, FPDFAction_GetURIPath, (P, P, void*, unsigned long))
#define X(result, name, arguments) result(*name) arguments = nullptr;
    GHN_PDFIUM(X)
#undef X
};

Pdfium::Pdfium(const std::string& library) : api_(std::make_unique<Api>()) {
    api_->handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!api_->handle) throw DocumentError("pdfium_library cannot be loaded: " + library);
#define X(result, name, arguments) \
    if (!(api_->name = reinterpret_cast<decltype(api_->name)>(::dlsym(api_->handle, #name)))) throw DocumentError("pdfium_library has no function " #name ": it is another library, or too old");
    GHN_PDFIUM(X)
#undef X
    api_->FPDF_InitLibrary();
}

Pdfium::~Pdfium() {
    if (api_->FPDF_DestroyLibrary) api_->FPDF_DestroyLibrary();
    if (api_->handle) ::dlclose(api_->handle);
}

namespace {

constexpr int kLinks = 200, kAnnotations = 2000, kObjects = 200000;
constexpr double kFine = 64;  // device units a point, so that places survive the whole numbers PDFium gives

struct Close {
    void (*close)(void*);
    void operator()(void* p) const { if (p) close(p); }
};
using Held = std::unique_ptr<void, Close>;

Held hold(void* p, void (*close)(void*), const char* what) {
    if (!p) throw DocumentError(what);
    return Held(p, Close{close});
}

bool right_to_left(unsigned c) { return (c >= 0x590 && c <= 0x8FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF); }

}  // namespace

Pdf::Pdf(const Pdfium& library, const std::string& bytes) : api_(library.api()) {
    document_ = api_.FPDF_LoadMemDocument64(bytes.data(), bytes.size(), nullptr);
    if (!document_) throw DocumentError(api_.FPDF_GetLastError() == 4 ? "the PDF is locked with a password" : "the PDF does not open: it is damaged or no PDF");
    pages_ = api_.FPDF_GetPageCount(document_);
}

Pdf::~Pdf() { api_.FPDF_CloseDocument(document_); }

std::pair<double, double> Pdf::size(int number) const {
    const auto page = hold(api_.FPDF_LoadPage(document_, number), api_.FPDF_ClosePage, "a page of the PDF does not open");
    return {api_.FPDF_GetPageWidthF(page.get()), api_.FPDF_GetPageHeightF(page.get())};
}

std::vector<std::pair<Box, std::string>> Pdf::page_links(void* page, int& budget) const {
    std::vector<std::pair<Box, std::string>> out;
    int position = 0;
    for (void* link = nullptr; budget > 0 && api_.FPDFLink_Enumerate(page, &position, &link); --budget) {
        void* action = api_.FPDFLink_GetAction(link);
        if (!action || api_.FPDFAction_GetType(action) != 3) continue;  // 3: a web address
        const auto size = api_.FPDFAction_GetURIPath(document_, action, nullptr, 0);
        if (size <= 1 || size > 8193) continue;
        std::string url(size, '\0');
        if (api_.FPDFAction_GetURIPath(document_, action, url.data(), size) != size) continue;
        url.resize(url.find('\0') == std::string::npos ? size : url.find('\0'));
        if ((!starts_with(url, "http://") && !starts_with(url, "https://")) || utf8_sanitize(url) != url) continue;
        Pdfium::Api::Rect r{};
        api_.FPDFLink_GetAnnotRect(link, &r);
        out.push_back({{r.left, r.top, r.right, r.bottom}, url});
    }
    return out;
}

std::string Pdf::plain_text(std::vector<std::string>& links) const {
    std::string all;
    int budget = kAnnotations;
    for (int i = 0; i < pages_; ++i) {
        const auto page = hold(api_.FPDF_LoadPage(document_, i), api_.FPDF_ClosePage, "a page of the PDF does not open");
        const auto text = hold(api_.FPDFText_LoadPage(page.get()), api_.FPDFText_ClosePage, "a page's text cannot be read");
        const int count = api_.FPDFText_CountChars(text.get());
        std::vector<unsigned short> units(static_cast<size_t>(std::max(0, count)) * 2 + 2);
        const int got = count > 0 ? api_.FPDFText_GetText(text.get(), 0, count, units.data()) : 0;
        std::vector<uint32_t> points;
        for (int k = 0; k + 1 < got; ++k) {  // the last unit is a zero
            const uint32_t u = units[static_cast<size_t>(k)], next = units[static_cast<size_t>(k) + 1];
            if (u >= 0xD800 && u < 0xDC00 && next >= 0xDC00 && next < 0xE000) { points.push_back(0x10000 + ((u - 0xD800) << 10) + (next - 0xDC00)); ++k; }
            else if (u < 0xD800 || u >= 0xE000) points.push_back(u);
        }
        if (i) all += '\n';
        all += utf8_encode(points);
        for (const auto& [_, url] : page_links(page.get(), budget))
            if (links.size() < static_cast<size_t>(kLinks) && std::find(links.begin(), links.end(), url) == links.end()) links.push_back(url);
    }
    std::string out;
    for (const auto& line : py_splitlines(all))
        if (const auto flat = collapse(line); !flat.empty()) out += (out.empty() ? "" : "\n") + flat;
    return out;
}

PageContent Pdf::content(int number) const {
    using Matrix = Pdfium::Api::Matrix;
    const auto held = hold(api_.FPDF_LoadPage(document_, number), api_.FPDF_ClosePage, "a page of the PDF does not open");
    void* page = held.get();
    PageContent out;
    out.width = api_.FPDF_GetPageWidthF(page);
    out.height = api_.FPDF_GetPageHeightF(page);
    if (!(out.width > 0) || !(out.height > 0) || out.width > 20000 || out.height > 20000) throw DocumentError("a page of the PDF has an impossible size");
    const int wide = static_cast<int>(std::lround(out.width * kFine)), high = static_cast<int>(std::lround(out.height * kFine));
    const auto shown = [&](double x, double y) {
        int px = 0, py = 0;
        api_.FPDF_PageToDevice(page, 0, 0, wide, high, 0, x, y, &px, &py);
        return std::pair{px / kFine, py / kFine};
    };
    const auto box_of = [&](double left, double bottom, double right, double top) {
        const auto [x1, y1] = shown(left, bottom);
        const auto [x2, y2] = shown(right, top);
        return Box{std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)};
    };

    int objects = 0;
    const auto through = [](const Matrix& m, double x, double y) { return std::pair{m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f}; };
    const auto look = [&](const auto& self, void* object, const Matrix& outer, int depth) -> void {
        if (++objects > kObjects) throw DocumentError("a page of the PDF holds too many drawn parts");
        const int kind = api_.FPDFPageObj_GetType(object);
        Matrix own{1, 0, 0, 1, 0, 0};
        api_.FPDFPageObj_GetMatrix(object, &own);
        if (kind == 5 && depth < 6) {  // a form: parts of its own, placed by its matrix
            const Matrix inner{own.a * outer.a + own.b * outer.c, own.a * outer.b + own.b * outer.d, own.c * outer.a + own.d * outer.c, own.c * outer.b + own.d * outer.d,
                               own.e * outer.a + own.f * outer.c + outer.e, own.e * outer.b + own.f * outer.d + outer.f};
            for (int i = 0; i < api_.FPDFFormObj_CountObjects(object); ++i)
                if (void* part = api_.FPDFFormObj_GetObject(object, static_cast<unsigned long>(i))) self(self, part, inner, depth + 1);
            return;
        }
        if (kind != 2 && kind != 3 && kind != 4) return;
        float left = 0, bottom = 0, right = 0, top = 0;
        if (!api_.FPDFPageObj_GetBounds(object, &left, &bottom, &right, &top)) return;
        const auto [x1, y1] = through(outer, left, bottom);
        const auto [x2, y2] = through(outer, right, top);
        const auto bounds = box_of(x1, y1, x2, y2);
        if (kind == 3) { out.images.push_back(bounds); return; }
        if (kind == 4) { out.drawings.push_back(bounds); return; }
        int fill = 0, stroke = 0;
        api_.FPDFPath_GetDrawMode(object, &fill, &stroke);
        if (!fill && !stroke) return;
        if (std::min(bounds.width(), bounds.height()) <= 3) {
            if (std::max(bounds.width(), bounds.height()) >= 5) out.rules.push_back(bounds);
            return;
        }
        std::vector<Box> lines;
        bool straight = stroke != 0;
        double at_x = 0, at_y = 0, from_x = 0, from_y = 0;
        const auto line = [&](double x, double y) {
            const Box b{std::min(at_x, x), std::min(at_y, y), std::max(at_x, x), std::max(at_y, y)};
            if (std::min(b.width(), b.height()) > 0.5) straight = false;
            else if (std::max(b.width(), b.height()) >= 5) lines.push_back(b);
            at_x = x;
            at_y = y;
        };
        for (int i = 0, count = api_.FPDFPath_CountSegments(object); i < count; ++i) {
            if (++objects > kObjects) throw DocumentError("a page of the PDF holds too many drawn parts");
            void* segment = api_.FPDFPath_GetPathSegment(object, i);
            float px = 0, py = 0;
            if (!segment || !api_.FPDFPathSegment_GetPoint(segment, &px, &py)) continue;
            const auto [ox, oy] = through(own, px, py);
            const auto [gx, gy] = through(outer, ox, oy);
            const auto [x, y] = shown(gx, gy);
            const int type = api_.FPDFPathSegment_GetType(segment);
            if (type == 2) { from_x = at_x = x; from_y = at_y = y; }
            else if (type == 0) line(x, y);
            else { straight = false; at_x = x; at_y = y; }
            if (api_.FPDFPathSegment_GetClose(segment)) line(from_x, from_y);
        }
        if (stroke) out.rules.insert(out.rules.end(), lines.begin(), lines.end());
        if (!straight) out.drawings.push_back(bounds);
    };
    for (int i = 0; i < api_.FPDFPage_CountObjects(page); ++i)
        if (void* object = api_.FPDFPage_GetObject(page, i)) look(look, object, Matrix{1, 0, 0, 1, 0, 0}, 0);

    int budget = kAnnotations;
    auto links = page_links(page, budget);
    for (auto& [box, _] : links) box = box_of(box.left, box.bottom, box.right, box.top);

    const auto held_text = hold(api_.FPDFText_LoadPage(page), api_.FPDFText_ClosePage, "a page's text cannot be read");
    void* text = held_text.get();
    Piece piece;
    Box last;
    size_t letters = 0, heavy = 0, upright = 0;
    const auto flush = [&] {
        while (!piece.text.empty() && piece.text.back() == ' ') {
            piece.text.pop_back();
            piece.words.back().text.pop_back();
            if (piece.words.back().text.empty()) piece.words.pop_back();
        }
        if (!piece.text.empty()) {
            piece.bold = heavy * 2 > letters;
            piece.vertical = letters > 1 && upright * 2 > letters;
            // Of upright letters the line's breadth is its width; both are the size of a letter.
            piece.size = piece.vertical ? piece.box.width() : piece.box.height();
            auto& words = piece.words;
            if (std::all_of(words.begin(), words.end(), [](const auto& w) { return w.link.empty(); })) words.clear();
            out.pieces.push_back(std::move(piece));
        }
        piece = {};
        letters = heavy = upright = 0;
    };
    const int count = api_.FPDFText_CountChars(text);
    for (int i = 0; i < count; ++i) {
        uint32_t c = api_.FPDFText_GetUnicode(text, i);
        if (c == '\r' || c == '\n') { flush(); continue; }
        if (api_.FPDFText_IsHyphen(text, i) == 1 && (i + 1 >= count || api_.FPDFText_GetUnicode(text, i + 1) == '\r' || c == 2 || c == 0xFFFE)) { piece.hyphen = true; flush(); continue; }
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < count) {
            const uint32_t low = api_.FPDFText_GetUnicode(text, i + 1);
            if (low >= 0xDC00 && low < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00); ++i; }
        }
        if (c < 32 || (c >= 0xD800 && c < 0xE000) || c == 0xFFFE || c == 0xFFFF) continue;
        const bool blank = is_py_space(c);
        if (blank || api_.FPDFText_IsGenerated(text, i) == 1) {
            if (!piece.text.empty() && piece.text.back() != ' ') piece.add(blank ? " " : utf8_encode(c), piece.words.empty() ? "" : piece.words.back().link);
            continue;
        }
        Pdfium::Api::Rect r{};
        if (!api_.FPDFText_GetLooseCharBox(text, i, &r)) continue;
        const auto box = box_of(r.left, r.bottom, r.right, r.top);
        if (!piece.text.empty()) {
            const double size = std::max({1.0, std::min(box.height(), last.height())});
            const double level = std::min(box.bottom, last.bottom) - std::max(box.top, last.top);
            const double on = box.left - last.right, back = last.left - box.right;
            const bool below = level < 0.4 * size && std::abs(box.left + box.right - last.left - last.right) < size && box.top - last.bottom < size && box.top > last.top;
            const bool beside = level >= 0.4 * size && ((on > -1.0 * size && on < 1.5 * size) || (right_to_left(c) && back > -1.0 * size && back < 1.5 * size));
            const bool ruled = beside && std::any_of(out.rules.begin(), out.rules.end(), [&](const auto& rule) {
                const double x = (rule.left + rule.right) / 2, y = (box.top + box.bottom) / 2;
                return rule.height() > rule.width() && rule.top <= y && rule.bottom >= y && x >= last.right - 2 && x <= box.left + 2;
            });
            if ((!beside && !below) || ruled || (below && letters > 1 && !upright) || (beside && upright > 1)) flush();
            else if (below) upright += upright ? 1 : 2;
        }
        std::string link;
        for (const auto& [area, url] : links)
            if ((box.left + box.right) / 2 >= area.left && (box.left + box.right) / 2 <= area.right && (box.top + box.bottom) / 2 >= area.top && (box.top + box.bottom) / 2 <= area.bottom) { link = url; break; }
        if (piece.text.empty()) piece.box = box;
        else piece.box.add(box);
        piece.add(utf8_encode(c), link);
        last = box;
        ++letters;
        heavy += api_.FPDFText_GetFontWeight(text, i) >= 600;
    }
    flush();
    return out;
}

Picture Pdf::draw(int number, double scale, long long max_pixels) const {
    const auto page = hold(api_.FPDF_LoadPage(document_, number), api_.FPDF_ClosePage, "a page of the PDF does not open");
    const double width = std::ceil(api_.FPDF_GetPageWidthF(page.get()) * scale), height = std::ceil(api_.FPDF_GetPageHeightF(page.get()) * scale);
    if (!(width >= 1) || !(height >= 1) || width * height > static_cast<double>(max_pixels)) throw DocumentError("a page drawn at this scale is over max_pixels_per_page");
    Picture out{static_cast<int>(width), static_cast<int>(height), {}};
    const size_t stride = static_cast<size_t>(out.width) * 4;
    std::string pixels(stride * static_cast<size_t>(out.height), '\xFF');
    const auto bitmap = hold(api_.FPDFBitmap_CreateEx(out.width, out.height, 3, pixels.data(), static_cast<int>(stride)), api_.FPDFBitmap_Destroy, "a page cannot be drawn");  // 3: blue, green, red, unused
    api_.FPDFBitmap_FillRect(bitmap.get(), 0, 0, out.width, out.height, 0xFFFFFFFF);
    api_.FPDF_RenderPageBitmap(bitmap.get(), page.get(), 0, 0, out.width, out.height, 0, 1);  // 1: with annotations
    out.rgb.resize(static_cast<size_t>(out.width) * static_cast<size_t>(out.height) * 3);
    for (size_t i = 0, o = 0; i < pixels.size(); i += 4, o += 3) {
        out.rgb[o] = pixels[i + 2];
        out.rgb[o + 1] = pixels[i + 1];
        out.rgb[o + 2] = pixels[i];
    }
    return out;
}

}  // namespace ghn::docs
