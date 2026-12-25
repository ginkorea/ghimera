// The instruction texts and reply shapes the AI roles work with. They are data taken over unchanged
// from the Python core (ai_texts.inc), so a call made by either core is the same call.
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"

namespace ghn::ai {

struct AiData {
    const char* name;
    const char* sha256;
    std::string_view text;
};

std::string_view ai_text(const std::string& name);            // throws std::out_of_range
const json::Value& reply_schema(std::string_view name);          // the same
const std::vector<AiData>& ai_texts();
const std::vector<AiData>& reply_schemas();
const std::vector<std::pair<std::string, std::string>>& ai_text_sources();  // Python file, digest it was taken from

// The schema of one call of a review in parts: the arrays hold exactly the selected keys and indices, and
// `proposal`, when given, fixes for each relation whether it asserts dates.
json::Value review_part_schema(json::Value schema, const json::Value& selection, long long max_findings,
                               const json::Value* proposal = nullptr, const std::vector<std::string>& quote_ids = {});

}  // namespace ghn::ai
