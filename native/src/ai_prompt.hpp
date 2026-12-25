// One request to an AI role: the packet of data it is given and the instructions that go with it.
#pragma once
#include <string>

#include "evidence.hpp"
#include "model_config.hpp"

namespace ghn::ai {

struct PromptInput {
    std::string task;  // plan | assessment | answer | review | verdict | grade | semantic_* | identity_*
    std::string intent;
    EvidenceContext evidence;
    // The other packet fields by the Python packet's names (questions, assessment, document, languages ...).
    json::Value more = json::Value::object();
    std::string judgment = {};  // the document_judgment schema, when passages chosen by scoring are judged
    bool reuses_kept_pages = false;  // the recipe has [research.retained_evidence]

    const json::Value* get(const char* name) const { return more.find(name); }
};

std::string packet_text(const PromptInput& prompt);
std::string system_text(const PromptInput& prompt, bool template_ids, const json::Value& schema);
std::string prompt_revision(const PromptInput& prompt, bool template_ids);
// The instructions and the packet, as an AiModel is asked.
std::vector<ModelMessage> prompt_messages(const PromptInput& prompt, bool template_ids, const json::Value& schema);

}  // namespace ghn::ai
