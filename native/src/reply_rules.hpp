// What a reply's shape alone cannot say: rules between its fields, and its settled form, which is the
// one the Python core records and hashes (fields in order, defaults filled in, empty options left out).
#pragma once
#include <string>

#include "json.hpp"

namespace ghn::ai {

// `type` is the Python core's name of the reply: ResearchPlan, Assessment, SemanticProposal and so on.
// `call` becomes its model_call. Throws std::invalid_argument when the reply contradicts itself.
json::Value settle_reply(const std::string& type, const json::Value& reply, const json::Value& call = {});

}  // namespace ghn::ai
