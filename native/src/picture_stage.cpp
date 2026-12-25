#include "picture_stage.hpp"

#include <algorithm>
#include <cmath>
#include <set>

#include <libxml/tree.h>

#include "graph.hpp"
#include "html.hpp"
#include "page_transcriber.hpp"
#include "picture_words.hpp"
#include "pictures.hpp"
#include "record_json.hpp"
#include "record_shapes.hpp"
#include "refusals.hpp"
#include "strict.hpp"
#include "url.hpp"

namespace ghn::ai {
namespace {

std::vector<std::string> texts(const json::Value* list) {
    std::vector<std::string> out;
    if (list && list->is_array()) for (const auto& one : list->as_array()) out.push_back(one.as_string());
    return out;
}

void folded(const std::vector<std::string>& terms, const std::string& where) {
    for (const auto& term : terms) if (py_strip(term).empty() || term != utf8_casefold(term)) strict::refuse(where, "holds words in small letters, none blank");
}

json::Value read_config(const json::Value& raw, const docs::Documents& documents) {
    const std::string w = "visuals";
    json::Value c;
    try { c = record::read("VisualConfig", raw); }
    catch (const record::RecordError& e) { throw SpecError("visuals: " + std::string(e.what())); }
    if (c.integer("max_images_per_page") > c.integer("max_candidates_per_page")) strict::refuse(w + ".max_images_per_page", "is at most max_candidates_per_page");
    if (c.integer("min_width") * c.integer("min_height") > c.integer("max_pixels")) strict::refuse(w, "asks for larger pictures than max_pixels allows");
    folded(texts(c.find("excluded_tokens")), w + ".excluded_tokens");
    folded(texts(c.find("candidate_terms")), w + ".candidate_terms");
    const auto languages = texts(c.find("languages")), fallback = texts(c.find("fallback_languages"));
    if (std::set(languages.begin(), languages.end()).size() != languages.size()) strict::refuse(w + ".languages", "names each language once");
    const auto route = [&](const std::vector<std::string>& wanted, const std::string& where) {
        if (wanted.empty() || !std::all_of(wanted.begin(), wanted.end(), [&](const auto& one) { return std::find(languages.begin(), languages.end(), one) != languages.end(); }))
            strict::refuse(where, "names some of visuals.languages");
    };
    route(fallback, w + ".fallback_languages");
    for (const auto& [language, wanted] : c.find("language_routes")->members()) route(texts(&wanted), w + ".language_routes." + language);
    if (record::given(c, "vision") != record::given(c, "reviewer")) strict::refuse(w, "sets vision and reviewer together");
    for (const auto* key : {"vision", "reviewer"})
        if (record::given(c, key) && c.find(key)->str("response_format") != "json_object") strict::refuse(w + "." + key, "needs response_format = \"json_object\"");
    // The engine is the one of the --documents file, so that a record never names another.
    const auto& s = documents.settings();
    if (!documents.reads_pictures()) strict::refuse(w, "needs tesseract_library in the --documents file");
    if (c.str("tesseract") != s.tesseract || c.str("tessdata_directory") != s.tessdata) strict::refuse(w + ".tesseract", "and tessdata_directory name the tesseract_library and tessdata_directory of the --documents file (a library file here, not the program)");
    for (const auto& language : languages) documents.language_digest(language);
    if (const auto* figures = c.find("pdf_figures")) {
        const auto fw = w + ".pdf_figures";
        check_renderer(*figures->find("renderer"), fw + ".renderer");
        if (figures->integer("max_figures") > figures->integer("max_candidates") || figures->integer("max_figures") > c.integer("max_images_per_page")) strict::refuse(fw + ".max_figures", "is at most max_candidates and max_images_per_page");
        if (figures->integer("max_crop_pixels") > figures->find("renderer")->integer("max_pixels_per_page") || figures->integer("max_crop_pixels") > c.integer("max_pixels") || figures->integer("max_crop_bytes") > c.integer("max_image_bytes"))
            strict::refuse(fw, "cuts within the limits for pages and pictures");
        folded(texts(figures->find("candidate_terms")), fw + ".candidate_terms");
        folded(texts(figures->find("excluded_terms")), fw + ".excluded_terms");
    }
    return c;
}

std::optional<PictureModel> model(const json::Value& raw, const char* key, ServiceWire& wire, const std::function<bool()>& cancelled) {
    const auto* one = raw.find(key);
    if (!one || one->is_null()) return std::nullopt;
    return PictureModel(read_model_service(*one, std::string("visuals.") + key), wire, true, cancelled);
}

bool furniture(const xmlNode* node) {
    static const std::set<std::string> tags{"script", "style", "noscript", "nav", "header", "footer"};
    for (auto* up = node->parent; up && up->type == XML_ELEMENT_NODE; up = up->parent) if (tags.contains(tag_of(up))) return true;
    return false;
}

// Caption and attributes as the Python core writes them, so that either version finds the same candidate.
std::string caption_of(xmlNode* image) {
    auto caption = py_strip(attr(image, "alt") + " " + attr(image, "title"));
    xmlNode* figure = image->parent;
    while (figure && !(figure->type == XML_ELEMENT_NODE && tag_of(figure) == "figure")) figure = figure->parent;
    const std::function<void(xmlNode*, bool)> walk = [&](xmlNode* node, bool inside) {
        for (auto* c = node->children; c; c = c->next) {
            if (c->type == XML_TEXT_NODE && inside) caption = py_strip(caption + " " + reinterpret_cast<const char*>(c->content));
            else if (c->type == XML_ELEMENT_NODE) walk(c, inside || tag_of(c) == "figcaption");
        }
    };
    if (figure) walk(figure, false);
    return caption;
}

PictureRules choice_rules(const json::Value& c, bool all) {
    PictureRules rules;
    rules.image_types = texts(c.find("image_types"));
    rules.best_size = false;
    rules.url_attributes = {"data-src", "src"};
    rules.max_attribute_chars = INT_MAX;
    if (const auto* r = c.find("responsive")) {
        rules.best_size = true;
        rules.srcset_attributes = texts(r->find("srcset_attributes"));
        rules.url_attributes = texts(r->find("url_attributes"));
        rules.all_declared = r->str("picture_media") == "all_declared";
        rules.max_attribute_chars = static_cast<int>(std::min<long long>(INT_MAX, r->integer("max_attribute_chars")));
        rules.max_variants = static_cast<int>(std::min<long long>(INT_MAX, r->integer("max_variants_per_attribute")));
        rules.max_picture_sources = static_cast<int>(std::min<long long>(INT_MAX, r->integer("max_picture_sources")));
        rules.max_declared_width = static_cast<int>(std::min<long long>(INT_MAX, r->integer("max_declared_width")));
        rules.max_declared_density = r->find("max_declared_density")->as_number();
    }
    if (all) return rules;
    rules.skip_words = texts(c.find("excluded_tokens"));
    rules.wanted_words = texts(c.find("candidate_terms"));
    rules.min_width = static_cast<int>(std::min<long long>(INT_MAX, c.integer("min_width")));
    rules.min_height = static_cast<int>(std::min<long long>(INT_MAX, c.integer("min_height")));
    return rules;
}

json::Value responsive(const PictureChoice& choice, const json::Value& policy, const std::string& markup_sha256, const std::string& encoding) {
    static const std::map<std::string, std::string> names{{"mixed_descriptors", "mixed_descriptor_space"}, {"no_size_within_limits", "no_bounded_variant"}};
    const auto& a = choice.about;
    const auto held = [&](const char* key) { const auto* v = a.find(key); return v ? *v : json::Value(); };
    json::Array omissions;
    if (const auto* omitted = a.find("omitted"))
        for (const auto& one : omitted->as_array()) { const auto named = names.find(one.as_string()); omissions.push_back(named == names.end() ? one : json::Value(named->second)); }
    return fields({{"schema", "ghimera.responsive-selection/1"}, {"policy_sha256", record::digest(policy)}, {"markup_sha256", markup_sha256}, {"markup_encoding", encoding}, {"attribute", a.str("attribute")},
                   {"attribute_sha256", sha256_hex(choice.attribute_value)}, {"source_token", choice.token}, {"width", held("srcset_width")}, {"density", held("srcset_density")}, {"picture_source_index", held("picture_source")},
                   {"media", a.str("media")}, {"sizes", a.str("sizes")}, {"declared_type", a.str("type")}, {"variants_seen", choice.seen}, {"omissions", omissions}});
}

const json::Value& object_of(const json::Value* value, const char* what) {
    if (!value || !value->is_object()) throw std::invalid_argument(std::string("the PDF's layout is not readable: ") + what);
    return *value;
}
double number_of(const json::Value& from, const char* key) {
    const auto* v = from.find(key);
    if (!v || !v->is_number() || !std::isfinite(v->as_number())) throw std::invalid_argument(std::string("the PDF's layout is not readable: ") + key);
    return v->as_number();
}

}  // namespace

FigureChoice choose_figures(const std::string& layout, const json::Value& rules) {
    FigureChoice out;
    if (static_cast<long long>(layout.size()) > rules.integer("max_layout_bytes")) { out.omissions = {"pdf_figure_layout_bound"}; return out; }
    const auto tree = json::parse(layout);
    static const json::Value none = json::Value::array();
    const auto list = [&](const json::Value& from, const char* key) -> const json::Array& {
        const auto* v = from.find(key);
        if (v && !v->is_array()) throw std::invalid_argument(std::string("the PDF's layout is not readable: ") + key);
        return (v ? *v : none).as_array();
    };
    const auto &pictures = list(tree, "pictures"), &words = list(tree, "texts");
    if (pictures.empty()) { out.omissions = {"no_native_pdf_figure_observations"}; return out; }
    if (static_cast<long long>(pictures.size()) > rules.integer("max_candidates")) { out.omissions = {"pdf_figure_candidate_bound"}; return out; }
    const auto wanted = texts(rules.find("candidate_terms")), unwanted = texts(rules.find("excluded_terms"));
    for (size_t i = 0; i < pictures.size(); ++i) {
        const auto omit = [&](const char* why) { out.omissions.push_back("figure:" + std::to_string(i) + ":" + why); };
        std::vector<std::string> said;
        for (const auto& caption : list(pictures[i], "captions")) {
            // Docling writes a reference as "cref"; its own reader also takes "$ref".
            auto to = caption.str("$ref").empty() ? caption.str("cref") : caption.str("$ref");
            if (!starts_with(to, "#/texts/")) continue;
            to = to.substr(8);
            if (to.empty() || to.size() > 9 || to.find_first_not_of("0123456789") != std::string::npos || std::stoul(to) >= words.size()) throw std::invalid_argument("a figure's caption is not in the PDF's layout");
            if (const auto* text = words[std::stoul(to)].find("text"); text && text->is_string()) said.push_back(text->as_string());
        }
        const auto caption = join(said, "\n"), low = utf8_casefold(caption);
        const auto holds = [&](const std::string& term) { return low.find(term) != std::string::npos; };
        if (std::any_of(unwanted.begin(), unwanted.end(), holds) || std::none_of(wanted.begin(), wanted.end(), holds)) { omit("unadmitted_caption"); continue; }
        const auto& places = list(pictures[i], "prov");
        if (places.size() != 1) { omit("ambiguous_page_region"); continue; }
        const auto page = places[0].integer("page_no");
        if (page < 1) throw std::invalid_argument("a figure's page number is wrong");
        const auto& size = object_of(object_of(object_of(tree.find("pages"), "pages").find(std::to_string(page)), "page").find("size"), "size");
        const double width = number_of(size, "width"), height = number_of(size, "height");
        if (width <= 0 || height <= 0) throw std::invalid_argument("a figure's page has no size");
        const auto& box = object_of(places[0].find("bbox"), "bbox");
        double top = number_of(box, "t"), bottom = number_of(box, "b");
        const auto origin = box.str("coord_origin");
        if (origin == "BOTTOMLEFT") { top = height - top; bottom = height - bottom; }
        else if (origin != "TOPLEFT") throw std::invalid_argument("a figure's place has no origin");
        const auto region = record::read("ImageRegion", fields({{"left", number_of(box, "l") / width}, {"top", top / height}, {"right", number_of(box, "r") / width}, {"bottom", bottom / height}}));
        if (region.find("left")->as_number() >= region.find("right")->as_number() || region.find("top")->as_number() >= region.find("bottom")->as_number()) throw std::invalid_argument("a figure has no area");
        if (static_cast<long long>(out.figures.size()) >= rules.integer("max_figures")) { omit("pdf_figure_admission_bound"); continue; }
        out.figures.push_back({static_cast<long long>(i), page - 1, region, caption});
    }
    return out;
}

PictureStage::PictureStage(const json::Value& raw, docs::Documents& documents, ServiceWire& wire, std::function<bool()> cancelled)
    : config_(read_config(raw, documents)), documents_(documents), vision_(model(raw, "vision", wire, cancelled)), reviewer_(model(raw, "reviewer", wire, cancelled)), cancelled_(std::move(cancelled)) {}

std::vector<const ServicePolicy*> PictureStage::services() const {
    if (!vision_) return {};
    return {&vision_->service().http, &reviewer_->service().http};
}

// Claims with their regions from one model, supported by another; nothing when it does not matter or is not borne out.
std::optional<json::Value> PictureStage::interpret(const std::string& bytes, const json::Value& ocr, const std::string& url, const Ports& ports) {
    const auto ask = [&](const PictureModel& model, const std::string& prompt, PictureModel::Call& call) {
        const auto& s = model.service();
        const auto name = s.model_id + "@" + s.revision;
        const auto done = [&] {
            if (!call.response_sha256.empty()) ports.log.append(step("visual", "vision_call:" + name + ":" + call.request_sha256 + ":" + call.response_sha256, {{"url", url}}));
        };
        try {
            model.ask(prompt, ocr.str("media_type"), bytes, call, [&](const std::string& request) {
                ++ports.spend.judge_calls;
                ports.log.append(step("visual_model", "vision_attempt:" + name + ":" + request, {{"url", url}}));
            }, {ports.models, "visual_model", url});
        } catch (...) {
            done();
            throw;
        }
        done();
    };
    const auto shaped = [](const char* shape, const std::string& text) {
        try {
            auto out = record::parse(shape, text);
            if (const auto* claims = out.find("claims")) for (const auto& claim : claims->as_array()) for (const auto& r : claim.find("regions")->as_array())
                if (r.find("left")->as_number() >= r.find("right")->as_number() || r.find("top")->as_number() >= r.find("bottom")->as_number()) record::refuse("a region has no area");
            return out;
        } catch (const record::RecordError& e) { throw AiError("adapter_contract", std::string("the model's reply has the wrong shape: ") + e.what()); }
    };
    PictureModel::Call stated, checked;
    ask(*vision_, vision_text("interpret") + python_json(fields({{"intent", ports.intent}, {"ocr", ocr}})), stated);
    const auto proposal = shaped("VisualProposal", stated.content);
    const auto image = ocr.str("image_sha256");
    if (proposal.str("image_sha256") != image) throw AiError("adapter_contract", "the model's reply is about another picture");
    if (!proposal.find("relevant")->as_bool()) return std::nullopt;
    const auto digest = record::digest(proposal);
    ask(*reviewer_, vision_text("interpret_review") + python_json(fields({{"intent", ports.intent}, {"ocr", ocr}, {"proposal", proposal}, {"proposal_sha256", digest}})), checked);
    const auto review = shaped("VisualReview", checked.content);
    if (review.str("image_sha256") != image || review.str("proposal_sha256") != digest) throw AiError("adapter_contract", "the check is about another picture or other claims");
    if (!review.find("relevant")->as_bool() || !review.find("supported")->as_bool()) return std::nullopt;
    const auto &a = vision_->service(), &b = reviewer_->service();
    return record::read("VisualInterpretation", fields({{"schema", "ghimera.visual-interpretation/1"}, {"image_sha256", image}, {"relevant", true}, {"claims", *proposal.find("claims")}, {"model_id", a.model_id}, {"model_revision", a.revision},
        {"reviewer_model_id", b.model_id}, {"reviewer_model_revision", b.revision}, {"request_sha256", stated.request_sha256}, {"response_sha256", stated.response_sha256},
        {"review_request_sha256", checked.request_sha256}, {"review_response_sha256", checked.response_sha256}}));
}

std::optional<json::Value> PictureStage::inspect(const json::Value& candidate, const std::string& bytes, const std::string& final_url, const std::string& type, const std::string& language, const Ports& ports) {
    docs::WordRules rules;
    rules.languages = docs::ocr_languages(*config_.find("language_routes"), texts(config_.find("fallback_languages")), language, false);
    rules.segmentation = static_cast<int>(config_.integer("page_segmentation"));
    rules.min_confidence = config_.find("min_word_confidence")->as_number();
    rules.max_words = config_.integer("max_ocr_spans");
    rules.max_chars = config_.integer("max_ocr_chars");
    rules.limits = json::Value::object();
    for (const auto* key : {"max_image_bytes", "max_pixels", "min_width", "min_height", "image_types"}) rules.limits.set(key, *config_.find(key));
    const auto ocr = docs::read_words(documents_, bytes, rules, cancelled_);
    if (type != ocr.str("media_type")) throw AiError("content_type_unwanted", "the picture was sent as " + type + " and is " + ocr.str("media_type"));
    std::optional<json::Value> interpretation;
    bool kept = false;
    std::string reason = "no_readable_text:no_configured_vision";
    if (vision_) {
        interpretation = interpret(bytes, ocr, final_url, ports);
        kept = interpretation.has_value();
        reason = "source_bound_visual_review";
    } else if (ocr.find("spans")->size()) {
        KeptPage words;
        std::vector<std::string> said;
        for (const auto& span : ocr.find("spans")->as_array()) said.push_back(span.str("text"));
        words.url = final_url;
        words.sha256 = ocr.str("image_sha256");
        words.title = candidate.str("caption").empty() ? "image OCR" : candidate.str("caption");
        words.text = join(said, " ");
        words.language = "und";
        const auto verdict = ports.judge(words);
        ports.log.append(step("verdict", "visual_ocr:" + verdict.decision + ":" + verdict.reason, {{"url", final_url}, {"model_call", verdict.call}}));
        kept = verdict.decision == "accept";
        reason = verdict.reason;
    }
    ports.log.append(step("visual", (kept ? "visual_retained:" : "visual_rejected:") + ocr.str("image_sha256") + ":" + reason, {{"url", candidate.str("url")}}));
    if (!kept) return std::nullopt;
    return record::read("ImageEvidence", fields({{"schema", "ghimera.image-evidence/1"}, {"candidate", candidate}, {"final_url", final_url}, {"sha256", ocr.str("image_sha256")}, {"raw", record::pack(bytes)}, {"ocr", ocr},
                                                 {"config_sha256", record::digest(config_)}, {"interpretation", interpretation ? *interpretation : json::Value()}, {"relevance_reason", reason}}));
}

namespace {
void take(std::vector<json::Value>& kept, std::optional<json::Value> one) {
    if (one && std::none_of(kept.begin(), kept.end(), [&](const auto& held) { return held.str("sha256") == one->str("sha256"); })) kept.push_back(std::move(*one));
}
}  // namespace

std::vector<json::Value> PictureStage::pictures(const KeptPage& page, const std::string& encoding, const Ports& ports) {
    const HtmlDoc doc(decode_body(page.raw, "text/html; charset=" + encoding));
    const auto wanted = choice_rules(config_, false), all = choice_rules(config_, true);
    const auto* policy = config_.find("responsive");
    std::vector<json::Value> kept;
    std::set<std::string> seen;
    long long index = 0, taken = 0;
    for (auto* image : doc.iter({"img"})) {
        if (furniture(image)) continue;
        if (++index > config_.integer("max_candidates_per_page") || taken >= config_.integer("max_images_per_page")) break;
        const auto admitted = choose_pictures(image, page.url, wanted);
        for (const auto& choice : choose_pictures(image, page.url, all)) {
            if (!seen.insert(choice.url).second) continue;
            if (!ports.permits(choice.url) || std::none_of(admitted.begin(), admitted.end(), [&](const auto& one) { return one.url == choice.url; })) {
                ports.log.append(step("visual", "visual_prefilter_rejected:no_image_download", {{"url", choice.url}}));
                continue;
            }
            if (++taken > config_.integer("max_images_per_page")) break;
            const auto held = [&](const char* key) { const auto* v = choice.about.find(key); return v ? *v : json::Value(); };
            auto candidate = fields({{"url", choice.url}, {"parent_url", page.url}, {"parent_sha256", page.sha256}, {"element_index", index}, {"caption", caption_of(image)},
                                     {"attributes", attr(image, "id") + " " + attr(image, "class") + " " + attr(image, "role") + " " + attr(image, "aria-hidden")},
                                     {"declared_width", held("declared_width")}, {"declared_height", held("declared_height")}});
            if (policy) candidate.set("responsive", responsive(choice, *policy, page.sha256, encoding));
            std::string code = "extraction_failed", detail;
            try {
                const auto got = ports.fetch(choice.url, config_.integer("max_image_bytes"));
                take(kept, inspect(record::read("ImageCandidate", candidate), got.body, got.final_url, got.content_type(), page.language, ports));
                continue;
            } catch (const AiError& e) {
                if (e.code == "ledger_sink_failed") throw;
                code = e.code;
                detail = e.what();
            } catch (const std::runtime_error& e) {
                detail = e.what();
            }
            ports.log.append(step("visual", "visual_refused:no_image_retained", {{"url", choice.url}, {"refusal", code}, {"detail", detail}}));
        }
    }
    return kept;
}

std::vector<json::Value> PictureStage::figures(const KeptPage& page, const json::Value& document_layout, const Ports& ports) {
    const auto* rules = config_.find("pdf_figures");
    std::vector<json::Value> kept;
    if (!rules) return kept;
    try {
        const auto chosen = document_layout.is_object() ? choose_figures(document_layout.str("docling_json"), *rules) : FigureChoice{{}, {"no_native_pdf_figure_layout"}};
        for (const auto& omission : chosen.omissions) ports.log.append(step("visual", "pdf_visual_gap:" + omission, {{"url", page.url}}));
        if (chosen.figures.empty()) return kept;
        const auto& renderer = *rules->find("renderer");
        auto limits = renderer;
        limits.set("max_crop_pixels", *rules->find("max_crop_pixels"));
        limits.set("max_crop_bytes", *rules->find("max_crop_bytes"));
        json::Array wanted;
        for (const auto& one : chosen.figures) wanted.push_back(fields({{"page_index", one.page}, {"region", one.region}}));
        const auto cut = documents_.ask("cut_figures", fields({{"body_b64", base64_encode(page.raw)}, {"figures", wanted}, {"limits", limits}}), cancelled_, renderer.find("timeout_seconds")->as_number());
        for (size_t i = 0; i < chosen.figures.size(); ++i) {
            const auto& figure = chosen.figures[i];
            const auto& picture = cut.find("figures")->as_array().at(i);
            const auto url = page.url + "#ghimera-figure=" + std::to_string(figure.index);
            const auto anchor = fields({{"schema", "ghimera.pdf-figure-anchor/1"}, {"source_sha256", page.sha256}, {"layout_sha256", *document_layout.find("sha256")}, {"page_index", figure.page}, {"region", figure.region},
                                        {"page_image_sha256", *picture.find("page_image_sha256")}, {"render_policy_sha256", record::digest(renderer)}, {"crop_policy_sha256", record::digest(*rules)}});
            const auto candidate = record::read("ImageCandidate", fields({{"url", url}, {"parent_url", page.url}, {"parent_sha256", page.sha256}, {"element_index", figure.index}, {"caption", figure.caption}, {"attributes", "native_pdf_figure"},
                {"declared_width", *picture.find("width")}, {"declared_height", *picture.find("height")}, {"pdf_crop", anchor}}));
            take(kept, inspect(candidate, record::unpack_standard(picture.str("png")), url, "image/png", page.language, ports));
        }
        return kept;
    } catch (const AiError& e) {
        if (e.code == "ledger_sink_failed") throw;
        ports.log.append(step("visual", "pdf_visual_refused:no_image_retained", {{"url", page.url}, {"refusal", e.code}, {"detail", std::string(e.what())}}));
    } catch (const std::exception& e) {
        ports.log.append(step("visual", "pdf_visual_refused:no_image_retained", {{"url", page.url}, {"refusal", "extraction_failed"}, {"detail", std::string(e.what())}}));
    }
    return {};
}

}  // namespace ghn::ai
