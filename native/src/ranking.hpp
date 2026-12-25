#pragma once

#include "spec.hpp"

namespace ghn {

class HtmlDoc;

struct RankedChart {
    std::string day;
    json::Array rows;
    std::vector<std::string> links;
    std::string text;
};

// A malformed chart throws before any of its rows can be delivered.
RankedChart read_ranked_chart(const HtmlDoc& doc, const RankedChartMapping& mapping, const std::string& url,
                              const std::string& observation_day);

}  // namespace ghn
