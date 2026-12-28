// ghimera.external-item/2 (docs/EXTERNAL-ITEM-2.md): /1 plus the watch, event, grounding,
// conversation and context blocks. One line = one JSON object, schema first, nulls left out.
#pragma once
#include "compat/video.hpp"
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

std::string item_schema();      // "ghimera.external-item/2"
extern const char* const kCollector;       // "ghimera-native"
extern const char* const kVersion;         // the core's version
inline constexpr auto kVideoCommentQuotaSuffix = compat::video::quota_suffix;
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
// --any-source: this process also delivers under any other valid name, as the Python watch did.
void deliver_any_source();
// Why items of this record source can't be delivered, or empty.
std::string undeliverable_source(const std::string& source);
bool official_source(const std::string& source);  // one of the deployment's own official publishers (names.hpp)
// Sources full of posts by private persons. They are not written to a live store until the operator says what was
// decided about that (--person-ruling).
bool person_ruling_given(const std::string& ruling);
const std::vector<std::string>& person_sources();

// Validate one item strictly (unknown fields, required fields, types, the /1 rules). Throws ItemRefused.
void check_item(const json::Value& item);
// Check published /2 bytes against their declared name without changing the sender's source allowlist.
void check_published_item(const json::Value& item, const std::string& format);
// Order the item's fields in wire order, schema first, drop nulls (recursively within blocks).
json::Value wire_order(const json::Value& item);
// One JSON Lines line (no newline).
std::string item_line(const json::Value& item);

}  // namespace ghn
