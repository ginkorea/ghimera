#pragma once

#include "spec.hpp"
#include "state.hpp"

namespace ghn {

json::Value import_publisher_state(const std::vector<Spec>& recipes, const std::string& bytes, State* state, double now);
json::Value export_publisher_state(const std::vector<Spec>& recipes, const std::string& bytes, State& state, double now);
json::Value publisher_delivery_checkpoint(const json::Value& item);
std::string publisher_delivery_counter(const std::string& watch);
std::string publisher_comment_delivery_counter(const std::string& watch);
bool publisher_comment_method(const std::string& method);
bool has_publisher_import(State& state, const std::string& source);

}  // namespace ghn
