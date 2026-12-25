#pragma once

#include "records.hpp"
#include "state.hpp"

namespace ghn {

bool telegram_peer(const std::string& id);
std::string telegram_cursor_scope(const std::string& watch, const std::string& site, const Seed& seed);
EventRecord telegram_record(const json::Value& wire, const std::string& peer, const TelegramRecipe& recipe);
json::Value telegram_delivery_checkpoint(const json::Value& wire);
std::string telegram_delivery_counter(const std::string& watch);
json::Value import_telegram_state(const Spec& spec, const std::string& snapshot, State* state, double now);
json::Value export_telegram_state(const Spec& spec, const std::string& snapshot, State& state, double now);

}  // namespace ghn
