// taipan.external-item/2 (docs/EXTERNAL-ITEM-2.md): /1 plus the watch, event, grounding,
// conversation and context blocks. One line = one JSON object, schema first, nulls left out.
#pragma once
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

extern const char* const kItemSchema;      // "taipan.external-item/2"
extern const char* const kCollector;       // "ghimera-native"
extern const char* const kVersion;         // the core's version
extern const std::vector<std::string> kItemFields;  // wire order

class ItemRefused : public std::runtime_error {
public:
    ItemRefused(std::string code, std::string field, const std::string& detail)
        : std::runtime_error(code + " at " + field + ": " + detail), code_(std::move(code)), field_(std::move(field)) {}
    const std::string& code() const { return code_; }
    const std::string& field() const { return field_; }

private:
    std::string code_, field_;
};

// The record sources a /2 item may name: the nine /1 sources and the six watch sources.
const std::vector<std::string>& item_sources();
// Sources held by the owner's US-persons posture (d-uspi-90-day-hash) until a ruling is named.
const std::vector<std::string>& uspi_held_sources();

// Validate one item strictly (unknown fields, required fields, types, the /1 rules). Throws ItemRefused.
void check_item(const json::Value& item);
// Order the item's fields in wire order, schema first, drop nulls (recursively within blocks).
json::Value wire_order(const json::Value& item);
// One JSON Lines line (no newline).
std::string item_line(const json::Value& item);

}  // namespace ghn
