#pragma once

#include "runner.hpp"

namespace ghn {

std::vector<MediaPosition> row_media(const std::string& base, const MediaRecipe&,
                                     const std::vector<std::string>& links);

// Capture attachments only after a parent identity and admission are known.
class PictureAbility {
    using Run = Runner::Run;
    Runner& engine_;

public:
    explicit PictureAbility(Runner& engine) : engine_(engine) {}
    // `language` is the page's, for reading its pictures; what was read goes into `readings`.
    json::Value capture_refs(Run& run, const Site& site, const std::string& item, const std::string& digest,
                             const std::string& published_at, const std::vector<MediaPosition>& positions,
                             const std::string& language = {}, json::Value* readings = nullptr);

private:
    // Decodes a picture and reads its words; an outcome when it is not to be stored.
    std::string read_picture(Run& run, const Site& site, const std::string& url, const std::string& body, const std::string& language, json::Value& found);
};

}  // namespace ghn
