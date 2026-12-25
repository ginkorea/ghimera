// Which pictures of a page to take ([sites.media.pictures]): the best declared size, with what the
// page says about each one, logos and icons left out (port of ghimera.responsive_images and
// ghimera.image_candidates). Nothing is downloaded here.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"

struct _xmlNode;

namespace ghn {

struct SrcsetVariant {
    std::string url;
    std::optional<long long> width;
    std::optional<double> density;
};
// The HTML srcset algorithm; throws std::length_error naming the limit a set exceeds.
std::vector<SrcsetVariant> parse_srcset(const std::string& value, const PictureRules& rules);

struct PictureChoice {
    std::string url;
    json::Value about;  // caption, declared size, and where the address came from
    std::string token, attribute_value;  // the address as written, and the whole attribute it stood in
    int seen = 1;                        // sizes that attribute declared
};
// The addresses to take for one <img>: none when it is decoration, hidden, or not wanted.
std::vector<PictureChoice> choose_pictures(::_xmlNode* image, const std::string& base, const PictureRules& rules);
bool wanted_picture(const std::string& said, const PictureRules& rules);

}  // namespace ghn
