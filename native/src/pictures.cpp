#include "pictures.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>

#include <libxml/tree.h>

#include "html.hpp"
#include "rx.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

bool space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

std::optional<SrcsetVariant> variant(const std::string& url, const std::vector<std::string>& descriptors) {
    static const Regex whole(R"(\A[0-9]+\z)"), decimal(R"(\A-?(?:[0-9]+(?:\.[0-9]+)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?\z)");
    SrcsetVariant v{url, {}, {}};
    bool height = false;
    for (const auto& token : descriptors) {
        const auto number = token.substr(0, token.size() - 1);
        const char unit = token.back();
        if ((unit == 'w' || unit == 'h') && whole.search(number)) {
            const auto value = number.size() > 18 ? 0 : std::stoll(number);
            if (!value || v.density || (unit == 'w' ? v.width.has_value() : height)) return std::nullopt;
            if (unit == 'w') v.width = value;
            else height = true;
        } else if (unit == 'x' && decimal.search(number)) {
            if (v.width || v.density || height) return std::nullopt;
            v.density = std::strtod(number.c_str(), nullptr);
            if (!std::isfinite(*v.density) || *v.density < 0) return std::nullopt;
        } else return std::nullopt;
    }
    if (height && !v.width) return std::nullopt;
    if (!v.width && !v.density) v.density = 1.0;
    return v;
}

std::string picture_url(const std::string& base, const std::string& observed) {
    if (observed.empty() || std::any_of(observed.begin(), observed.end(), [](unsigned char c) { return c < 33 || c == 127; })) return "";
    const auto url = url_join(base, observed);
    return is_authored_http_url(url) ? url : "";
}

xmlNode* ancestor(xmlNode* node, const char* tag) {
    for (auto* up = node->parent; up && up->type == XML_ELEMENT_NODE; up = up->parent) if (tag_of(up) == tag) return up;
    return nullptr;
}

void gather(xmlNode* node, const std::string& tag, const xmlNode* before, std::vector<xmlNode*>& out, bool& reached) {
    for (auto* c = node->children; c && !reached; c = c->next) {
        if (c == before) { reached = true; return; }
        if (c->type != XML_ELEMENT_NODE) continue;
        if (tag_of(c) == tag) out.push_back(c);
        gather(c, tag, before, out, reached);
    }
}

std::vector<xmlNode*> inside(xmlNode* node, const std::string& tag, const xmlNode* before = nullptr) {
    std::vector<xmlNode*> out;
    bool reached = false;
    if (node) gather(node, tag, before, out, reached);
    return out;
}

}  // namespace

std::vector<SrcsetVariant> parse_srcset(const std::string& value, const PictureRules& rules) {
    if (py_len(value) > static_cast<size_t>(rules.max_attribute_chars)) throw std::length_error("attribute_chars");
    std::vector<SrcsetVariant> out;
    size_t at = 0;
    for (int tried = 1;; ++tried) {
        while (at < value.size() && (space(value[at]) || value[at] == ',')) ++at;
        if (at == value.size()) return out;
        if (tried > rules.max_variants) throw std::length_error("variant_count");
        const auto start = at;
        while (at < value.size() && !space(value[at])) ++at;
        auto url = value.substr(start, at - start);
        std::vector<std::string> descriptors;
        if (url.back() == ',') {
            url.erase(url.find_last_not_of(',') + 1);
        } else {
            std::string current;
            bool parens = false;
            for (; at < value.size(); ++at) {
                const char c = value[at];
                if (parens) { current += c; parens = c != ')'; continue; }
                if (c == ',') break;
                if (space(c)) { if (!current.empty()) descriptors.push_back(std::move(current)); current.clear(); continue; }
                current += c;
                parens = c == '(';
            }
            if (!current.empty()) descriptors.push_back(std::move(current));
        }
        if (auto one = variant(url, descriptors)) out.push_back(std::move(*one));
    }
}

bool wanted_picture(const std::string& said, const PictureRules& rules) {
    const auto text = utf8_casefold(said);
    const auto holds = [&](const auto& word) { return text.find(utf8_casefold(word)) != std::string::npos; };
    return std::none_of(rules.skip_words.begin(), rules.skip_words.end(), holds) &&
           (rules.wanted_words.empty() || std::any_of(rules.wanted_words.begin(), rules.wanted_words.end(), holds));
}

std::vector<PictureChoice> choose_pictures(xmlNode* image, const std::string& base, const PictureRules& rules) {
    static const std::set<std::string> furniture{"script", "style", "noscript", "nav", "header", "footer"};
    for (auto* up = image->parent; up && up->type == XML_ELEMENT_NODE; up = up->parent) if (furniture.count(tag_of(up))) return {};
    if (attr(image, "aria-hidden") == "true" || attr(image, "role") == "presentation") return {};

    auto caption = attr(image, "alt") + " " + attr(image, "title");
    for (auto* text : inside(ancestor(image, "figure"), "figcaption")) caption += " " + text_content(text);
    caption = collapse(caption);
    std::string attributes;
    for (const char* name : {"id", "class", "role", "aria-hidden"}) attributes += attr(image, name) + " ";
    std::optional<long long> width, height;
    static const Regex size(R"(\A[0-9]{1,8}\z)");
    if (const auto w = attr(image, "width"); size.search(w)) width = std::stoll(w);
    if (const auto h = attr(image, "height"); size.search(h)) height = std::stoll(h);
    if ((width && *width < rules.min_width) || (height && *height < rules.min_height)) return {};

    std::vector<PictureChoice> out;
    auto omitted = json::Value::array();
    const auto omit = [&](const std::string& why) {
        const auto& said = omitted.as_array();
        if (std::none_of(said.begin(), said.end(), [&](const auto& one) { return one.as_string() == why; })) omitted.push(why);
    };
    const auto limit = static_cast<size_t>(rules.max_attribute_chars);
    // One address per group of declared sizes. Alternatives for other screens are kept as alternatives:
    // nothing here knows how wide a reader's window is.
    const auto take = [&](xmlNode* node, int source) {
        const auto media = attr(node, "media"), sizes = attr(node, "sizes"), type = attr(node, "type");
        if (std::max({media.size(), sizes.size(), type.size()}) > limit) return omit("metadata_chars");
        if (source >= 0 && ((!type.empty() && std::find(rules.image_types.begin(), rules.image_types.end(), type) == rules.image_types.end()) ||
                            (!media.empty() && !rules.all_declared))) return omit("picture_type_or_media");
        std::string url, from, token, written;
        int seen = 1;
        SrcsetVariant chosen;
        if (rules.best_size) for (const auto& name : rules.srcset_attributes) {
            const auto value = attr(node, name.c_str());
            if (value.empty()) continue;
            std::vector<SrcsetVariant> variants;
            try { variants = parse_srcset(value, rules); }
            catch (const std::length_error& why) { omit(why.what()); continue; }
            const auto wide = [](const auto& v) { return v.width.has_value(); };
            if (std::any_of(variants.begin(), variants.end(), wide) && !std::all_of(variants.begin(), variants.end(), wide)) {
                omit("mixed_descriptors");  // widths and densities cannot be ranked against each other
                continue;
            }
            double best = 0;
            for (const auto& v : variants) {
                const double rank = v.width ? static_cast<double>(*v.width) : *v.density;
                const auto address = picture_url(base, v.url);
                if (address.empty() || rank <= best || rank > (v.width ? rules.max_declared_width : rules.max_declared_density)) continue;
                best = rank;
                url = address;
                token = v.url;
                chosen = v;
            }
            if (!url.empty()) { from = name; written = value; seen = static_cast<int>(variants.size()); break; }
            omit("no_size_within_limits");
        }
        if (url.empty() && source < 0) for (const auto& name : rules.url_attributes) {
            const auto value = attr(node, name.c_str());
            if (value.size() > limit) { omit("attribute_chars"); continue; }
            if (url = picture_url(base, value); !url.empty()) { from = name; token = written = value; break; }
        }
        if (url.empty() || !wanted_picture(url + " " + caption + " " + attributes, rules)) return;
        auto about = json::Value::object();
        about.set("url", url);
        about.set("caption", py_prefix(caption, 1000));
        about.set("attribute", from);
        if (chosen.width) about.set("srcset_width", *chosen.width);
        if (chosen.density) about.set("srcset_density", *chosen.density);
        if (width) about.set("declared_width", *width);
        if (height) about.set("declared_height", *height);
        if (source >= 0) about.set("picture_source", source);
        if (!media.empty()) about.set("media", media);
        if (!sizes.empty()) about.set("sizes", sizes);
        if (!type.empty()) about.set("type", type);
        out.push_back({url, std::move(about), token, written, seen});
    };
    // libxml2 nests <source> elements, so an <img> after two of them sits inside both.
    if (rules.best_size) {
        const auto sources = inside(ancestor(image, "picture"), "source", image);
        if (sources.size() > static_cast<size_t>(rules.max_picture_sources)) omit("picture_source_count");
        else for (size_t i = 0; i < sources.size(); ++i) take(sources[i], static_cast<int>(i));
    }
    take(image, -1);
    if (omitted.size()) for (auto& one : out) one.about.set("omitted", omitted);
    return out;
}

}  // namespace ghn
