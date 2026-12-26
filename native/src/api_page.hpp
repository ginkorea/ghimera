#pragma once

#include "records.hpp"

namespace ghn {
struct ApiPage {
    json::Array rows;
    std::map<size_t, std::string> parents;
    std::string next;
};

ApiPage api_page(const Seed&, const std::string& bytes, const std::string& zone);
void bind_api_parent(EventRecord&, const ApiPage&, size_t index);
bool api_stalled(json::Value& progress, const json::Array& rows, int maximum);
bool public_continuation(const Seed&, const std::string& url);
}  // namespace ghn
