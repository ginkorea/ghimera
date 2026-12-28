#pragma once

#include "owner_post.hpp"

namespace ghn {

struct OwnerPostCommentPage {
    std::vector<OwnerPostObservation> items;
    std::vector<std::string> parents;
    std::string next;
};

std::string owner_post_comment_url(const OwnerPostCommentRecipe& plan, const OwnerPostLead& lead,
                                   const std::string& parent, const std::string& cursor);
OwnerPostCommentPage owner_post_comment_page(const std::string& bytes, const OwnerPostRecipe& recipe,
                                             const OwnerPostLead& lead, const std::string& article_id,
                                             const std::string& parent, const std::string& cursor,
                                             const json::Value& community);

}  // namespace ghn
