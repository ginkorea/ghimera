#pragma once

#include "html.hpp"
#include "records.hpp"

namespace ghn {

struct NaverLead {
    std::string owner, post, route, query, title, snippet, published, club;
    std::string key(const NaverRecipe& recipe) const;
    json::Value saved() const;
};

struct NaverDiscovery {
    std::vector<NaverLead> leads;
    std::string next;
};

struct NaverObservation {
    Extracted content;
    EventRecord event;
};

std::string naver_url(std::string url, const NaverLead& lead);
double naver_seen_until(double at, int retention_days);
std::optional<NaverLead> naver_lead(const json::Value& saved);
std::vector<std::string> naver_linked_blogs(const NaverRecipe& recipe, const std::vector<std::string>& links);
NaverDiscovery naver_discovery(const NaverRecipe& recipe, const Seed& seed, const std::string& body);
std::string naver_club_id(const std::string& body);
std::optional<NaverObservation> naver_observation(const NaverRecipe& recipe, const NaverLead& lead,
                                                 const std::string& body, const std::string& final_url,
                                                 int status);
std::string naver_reaction_query(const NaverRecipe& recipe, const std::vector<std::string>& ids);
std::string naver_reaction_id(const NaverRecipe& recipe, const NaverLead& lead);
json::Value naver_reactions(const std::string& body);

std::string naver_delivery_counter(const std::string& watch);
json::Value naver_delivery_checkpoint(const json::Value& item, const std::string& day);

}  // namespace ghn
