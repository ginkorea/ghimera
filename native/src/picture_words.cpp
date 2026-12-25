#include "picture_words.hpp"

#include "record_json.hpp"
#include "record_shapes.hpp"
#include "util.hpp"

namespace ghn::docs {

using ai::fields;

json::Value read_words(Documents& documents, const std::string& picture, const WordRules& rules, const std::function<bool()>& cancelled, long long* omitted) {
    if (static_cast<long long>(picture.size()) > rules.limits.integer("max_image_bytes")) throw DocumentError("the picture is over max_image_bytes");
    auto request = fields({{"body_b64", base64_encode(picture)}, {"limits", rules.limits}});
    auto packs = json::Value::object();
    if (!rules.languages.empty()) {
        request.set("languages", ai::strings(rules.languages));
        request.set("page_segmentation", rules.segmentation);
        for (const auto& language : rules.languages) packs.set(language, documents.language_digest(language));
    }
    const auto found = documents.ask("read_picture", std::move(request), cancelled);
    json::Array spans;
    long long chars = 0;
    for (const auto& word : found.find("spans")->as_array()) {
        if (word.find("confidence")->as_number() < rules.min_confidence) continue;
        chars += static_cast<long long>(py_len(word.str("text"))) + 1;
        if (static_cast<long long>(spans.size()) < rules.max_words && chars <= rules.max_chars) spans.push_back(word);
        else if (omitted) ++*omitted;
        else throw DocumentError("the picture holds more words than its limits allow");
    }
    return record::read("OcrResult", fields({{"image_sha256", sha256_hex(picture)}, {"width", *found.find("width")}, {"height", *found.find("height")}, {"media_type", *found.find("media_type")}, {"spans", spans},
                                             {"engine_revision", "tesseract:sha256:" + documents.engine(documents.settings().tesseract)}, {"language_pack_sha256", packs}}));
}

std::vector<std::string> ocr_languages(const json::Value& routes, const std::vector<std::string>& fallback, const std::string& language, bool shorten) {
    const json::Value* route = routes.is_object() ? routes.find(language) : nullptr;
    if (!route && shorten && routes.is_object()) route = routes.find(language.substr(0, language.find('-')));
    if (!route) return fallback;
    std::vector<std::string> out;
    for (const auto& one : route->as_array()) out.push_back(one.as_string());
    return out;
}

}  // namespace ghn::docs
