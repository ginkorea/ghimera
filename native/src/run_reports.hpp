#pragma once
#include "json.hpp"

namespace ghn::ops {

void merge_standing_report(json::Value& current, const json::Value& earlier);
json::Value add_feed(const json::Value& earlier, const json::Value& later);

}  // namespace ghn::ops
