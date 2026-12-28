#pragma once

#include "html.hpp"
#include "records.hpp"

namespace ghn {

struct OwnerPostLead {
    std::string owner, post, route, query, title, snippet, published, club;
    std::string key(const OwnerPostRecipe& recipe) const;
    json::Value saved() const;
};

struct OwnerPostDiscovery {
    std::vector<OwnerPostLead> leads;
    std::string next;
};

struct OwnerPostObservation {
    Extracted content;
    EventRecord event;
};

std::string owner_post_url(std::string url, const OwnerPostLead& lead);
double owner_post_seen_until(double at, int retention_days);
std::optional<OwnerPostLead> owner_post_lead(const json::Value& saved);
std::vector<std::string> owner_post_linked_blogs(const OwnerPostRecipe& recipe, const std::vector<std::string>& links);
OwnerPostDiscovery owner_post_discovery(const OwnerPostRecipe& recipe, const Seed& seed, const std::string& body);
std::string owner_post_club_id(const std::string& body);
std::optional<OwnerPostObservation> owner_post_observation(const OwnerPostRecipe& recipe, const OwnerPostLead& lead,
                                                           const std::string& body, const std::string& final_url,
                                                           int status);
std::string owner_post_reaction_query(const OwnerPostRecipe& recipe, const std::vector<std::string>& ids);
std::string owner_post_reaction_id(const OwnerPostRecipe& recipe, const OwnerPostLead& lead);
json::Value owner_post_reactions(const std::string& body);

std::string owner_post_delivery_counter(const std::string& watch);
json::Value owner_post_delivery_checkpoint(const json::Value& item, const std::string& day);

}  // namespace ghn
