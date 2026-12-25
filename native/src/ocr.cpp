#include "ocr.hpp"

#include <dlfcn.h>

#include <algorithm>
#include <cstdint>

#include "util.hpp"

namespace ghn::docs {

struct Tesseract::Api {
    using P = void*;
    using T = const char*;
    void* handle = nullptr;
#define GHN_TESSERACT(X) \
    X(T, TessVersion, ()) X(P, TessBaseAPICreate, ()) X(void, TessBaseAPIDelete, (P)) X(int, TessBaseAPIInit3, (P, T, T)) X(void, TessBaseAPISetPageSegMode, (P, int)) \
    X(void, TessBaseAPISetImage, (P, const unsigned char*, int, int, int, int)) X(int, TessBaseAPIRecognize, (P, P)) X(P, TessBaseAPIGetIterator, (P)) \
    X(int, TessBaseAPIDetectOrientationScript, (P, int*, float*, T*, float*)) X(void, TessResultIteratorDelete, (P)) X(P, TessResultIteratorGetPageIterator, (P)) \
    X(int, TessResultIteratorNext, (P, int)) X(char*, TessResultIteratorGetUTF8Text, (P, int)) X(float, TessResultIteratorConfidence, (P, int)) \
    X(int, TessPageIteratorBoundingBox, (P, int, int*, int*, int*, int*)) X(void, TessDeleteText, (T)) \
    X(P, pixReadMem, (const unsigned char*, size_t)) X(P, pixConvertTo32, (P)) X(int, pixGetWidth, (P)) X(int, pixGetHeight, (P)) X(int, pixGetWpl, (P)) X(uint32_t*, pixGetData, (P)) \
    X(void, pixDestroy, (P*))
#define X(result, name, arguments) result(*name) arguments = nullptr;
    GHN_TESSERACT(X)
#undef X
};

Tesseract::Tesseract(const std::string& library, std::string tessdata) : api_(std::make_unique<Api>()), tessdata_(std::move(tessdata)) {
    api_->handle = ::dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!api_->handle) throw DocumentError("tesseract_library cannot be loaded: " + library);
#define X(result, name, arguments) \
    if (!(api_->name = reinterpret_cast<decltype(api_->name)>(::dlsym(api_->handle, #name)))) throw DocumentError("tesseract_library has no function " #name ": it is another library, or too old");
    GHN_TESSERACT(X)
#undef X
}

// Tesseract registers clean-up of its own with the process, so the library stays loaded.
Tesseract::~Tesseract() = default;

std::string Tesseract::version() const { return api_->TessVersion(); }

Picture Tesseract::decode(const std::string& bytes) const {
    void* first = api_->pixReadMem(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
    if (!first) throw DocumentError("the picture cannot be decoded");
    void* full = api_->pixConvertTo32(first);
    api_->pixDestroy(&first);
    if (!full) throw DocumentError("the picture cannot be decoded");
    Picture out{api_->pixGetWidth(full), api_->pixGetHeight(full), {}};
    const auto* data = api_->pixGetData(full);
    const auto words = static_cast<size_t>(api_->pixGetWpl(full));
    out.rgb.reserve(static_cast<size_t>(out.width) * static_cast<size_t>(out.height) * 3);
    for (size_t y = 0; y < static_cast<size_t>(out.height); ++y)
        for (size_t x = 0; x < static_cast<size_t>(out.width); ++x)
            for (const int shift : {24, 16, 8}) out.rgb += static_cast<char>(data[y * words + x] >> shift & 0xFF);
    api_->pixDestroy(&full);
    return out;
}

struct Tesseract::Session {
    const Api& api;
    void* reader;
    Session(const Tesseract& t, const std::string& languages, int segmentation, const Picture& picture) : api(*t.api_), reader(api.TessBaseAPICreate()) {
        if (api.TessBaseAPIInit3(reader, t.tessdata_.c_str(), languages.c_str()) != 0) {
            api.TessBaseAPIDelete(reader);
            throw DocumentError("Tesseract cannot use the language files " + languages);
        }
        api.TessBaseAPISetPageSegMode(reader, segmentation);
        api.TessBaseAPISetImage(reader, reinterpret_cast<const unsigned char*>(picture.rgb.data()), picture.width, picture.height, 3, picture.width * 3);
    }
    ~Session() { api.TessBaseAPIDelete(reader); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
};

std::vector<OcrText> Tesseract::read(const Picture& picture, const std::vector<std::string>& languages, int segmentation, Level level) const {
    const Session session(*this, join(languages, "+"), segmentation, picture);
    if (api_->TessBaseAPIRecognize(session.reader, nullptr) != 0) throw DocumentError("Tesseract failed on a picture");
    std::vector<OcrText> out;
    void* at = api_->TessBaseAPIGetIterator(session.reader);
    if (!at) return out;
    const int unit = static_cast<int>(level);
    do {
        int left = 0, top = 0, right = 0, bottom = 0;
        if (!api_->TessPageIteratorBoundingBox(api_->TessResultIteratorGetPageIterator(at), unit, &left, &top, &right, &bottom)) continue;
        char* found = api_->TessResultIteratorGetUTF8Text(at, unit);
        if (!found) continue;
        const auto text = py_strip(found);
        api_->TessDeleteText(found);
        if (text.empty() || right <= left || bottom <= top) continue;
        out.push_back({text, std::clamp(static_cast<double>(api_->TessResultIteratorConfidence(at, unit)), 0.0, 100.0),
                       {static_cast<double>(left), static_cast<double>(top), static_cast<double>(right), static_cast<double>(bottom)}});
    } while (api_->TessResultIteratorNext(at, unit));
    api_->TessResultIteratorDelete(at);
    return out;
}

int Tesseract::degrees_to_turn(const Picture& picture, double least_confidence) const {
    const Session session(*this, "osd", 0, picture);
    int degrees = 0;
    float sure = 0, script_sure = 0;
    const char* script = nullptr;
    if (!api_->TessBaseAPIDetectOrientationScript(session.reader, &degrees, &sure, &script, &script_sure) || sure < least_confidence) return 0;
    if (degrees != 0 && degrees != 90 && degrees != 180 && degrees != 270) throw DocumentError("Tesseract gave an orientation that is no quarter turn");
    return (360 - degrees) % 360;
}

namespace {

// Tesseract sets Chinese and Japanese letters apart with spaces that the page does not have.
std::string close_up(const std::string& text) {
    const auto dense = [](uint32_t c) { return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFF60) || (c >= 0x20000 && c <= 0x3FFFF); };
    const auto letters = utf8_decode(text);
    std::vector<uint32_t> out;
    for (size_t i = 0; i < letters.size(); ++i)
        if (letters[i] != ' ' || !i || i + 1 == letters.size() || !dense(letters[i - 1]) || !dense(letters[i + 1])) out.push_back(letters[i]);
    return utf8_encode(out);
}

}  // namespace

std::vector<Piece> Tesseract::scan(const Picture& picture, const Box& area, const ScanRules& rules, int* told) const {
    const int degrees = rules.turn ? degrees_to_turn(picture, rules.least_turn_confidence) : 0;
    if (told) *told = degrees;
    std::vector<Piece> out;
    for (const auto& line : read(degrees ? turned(picture, degrees) : picture, rules.languages, rules.segmentation, Level::line)) {
        const auto b = unturned(line.box, degrees, picture.width, picture.height);
        Piece piece;
        piece.text = close_up(collapse(line.text));
        piece.box = {area.left + b.left / rules.scale, area.top + b.top / rules.scale, area.left + b.right / rules.scale, area.top + b.bottom / rules.scale};
        piece.size = line.box.height() / rules.scale;
        piece.confidence = line.confidence / 100;
        piece.ocr = true;
        out.push_back(std::move(piece));
    }
    return out;
}

}  // namespace ghn::docs
