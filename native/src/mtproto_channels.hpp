#pragma once

#include "records.hpp"

namespace ghn {

bool mtproto_peer(const std::string& id);
std::string mtproto_cursor_scope(const std::string& watch, const std::string& site, const Seed& seed);
EventRecord mtproto_record(const json::Value& wire, const std::string& peer, const SessionChannels& recipe,
                           SourceId owner);
json::Value mtproto_delivery_checkpoint(const json::Value& wire);
std::string mtproto_delivery_counter(const std::string& watch);
}  // namespace ghn
