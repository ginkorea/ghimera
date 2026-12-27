#pragma once
#include "json.hpp"

namespace ghn {
class State;
}

namespace ghn::ops {

// Call inside the transaction publishing the final run record.
void attach_delivery_receipts(State& state, const std::string& run_id, json::Value& receipt);
void merge_standing_report(json::Value& current, const json::Value& earlier);
json::Value add_feed(const json::Value& earlier, const json::Value& later);

}  // namespace ghn::ops
