#pragma once

#include "naver.hpp"

namespace ghn {

struct NaverCommentPage {
    std::vector<NaverObservation> items;
    std::vector<std::string> parents;
    std::string next;
};

std::string naver_comment_url(const NaverCommentRecipe& plan, const NaverLead& lead,
                              const std::string& parent, const std::string& cursor);
NaverCommentPage naver_comment_page(const std::string& bytes, const NaverRecipe& recipe, const NaverLead& lead,
                                    const std::string& article_id, const std::string& parent,
                                    const std::string& cursor, const json::Value& community);

}  // namespace ghn
