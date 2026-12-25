// The AI servers a recipe names, as the Python core's recipes write them: [models.*] for the four
// roles, and the encoders of [scoring]. No server, address or model is known to the program itself.
#pragma once
#include <string>
#include <vector>

#include "json.hpp"
#include "service.hpp"

namespace ghn::ai {

struct ContextRules {  // how much of the kept pages one call may show
    long long max_documents = 0, max_chars = 0, window_chars = 0, max_windows_per_document = 0, overlap_chars = 0;
};

struct AiService {
    ServicePolicy http;
    std::string schema, model_id, revision, served_model;
    bool require_usage = false;
    long long max_input_chars = 0;
    json::Value record;  // every setting, as call records keep it; never a credential or its name

    json::Value identity() const;  // {"model_id", "revision", "location"}
};

struct ModelService : AiService {
    long long max_output_tokens = 0;
    double temperature = 0, top_p = 1;
    std::string response_format;
    bool template_ids = false;  // citations come back as numbers and are turned into quotes here
    json::Value generation;     // extra request fields that steer the model's reasoning, or null
    ContextRules context;
};

struct EmbeddingService : AiService {
    long long dimensions = 0, max_batch_texts = 0, max_text_chars = 0;
    bool request_dimensions = false;
    std::string text_prefix;
};

struct ModelBindings {
    ModelService planner, analyst, reviewer, judge;
    const ModelService& role(const std::string& name) const;
    void require_distinct_reviewer() const;  // throws SpecError when the analyst would review itself
};

ModelService read_model_service(const json::Value& raw, const std::string& where);
EmbeddingService read_embedding_service(const json::Value& raw, const std::string& where);
ModelBindings read_model_bindings(const json::Value& raw, const std::string& where = "models");

// Settings the Python core used to have and now refuses by name.
void refuse_removed(const json::Value& raw, const std::vector<std::string>& names, const std::string& where);

}  // namespace ghn::ai
