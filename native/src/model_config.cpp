#include "model_config.hpp"

#include "record_json.hpp"
#include "url.hpp"

namespace ghn::ai {

using strict::refuse;

namespace {

double number(strict::Model& m, const std::string& key, double low, bool inclusive, double high) {
    if (!m.get(key)) refuse(m.where() + "." + key, "is required");
    return m.flt(key, 0, low, inclusive, high);
}

long long count(strict::Model& m, const std::string& key, long long low = 1) {
    if (!m.get(key)) refuse(m.where() + "." + key, "is required");
    return m.integer(key, 0, low);
}

bool flag(strict::Model& m, const std::string& key) {
    if (!m.get(key)) refuse(m.where() + "." + key, "is required");
    return m.boolean(key, false);
}

// The settings both kinds of server share, in the order the Python core's record has them.
void read_common(strict::Model& m, AiService& s, const std::string& path, const std::string& gateway_schema, bool encoder) {
    s.http = read_service(m, encoder);
    if (s.http.authorization == "api_key") refuse(m.where() + ".authorization", "is one of none, bearer");
    if (!ends_with(url_split(s.http.endpoint).path, path)) refuse(m.where() + ".endpoint", "ends in " + path);
    s.model_id = m.str("model_id", "", true);
    s.revision = m.str("revision", "", true);
    s.served_model = m.str("served_model", "", true);
    for (const auto* text : {&s.model_id, &s.revision, &s.served_model})
        if (py_strip(*text).empty()) refuse(m.where(), "model_id, revision and served_model are not blank");
    s.require_usage = flag(m, "require_usage");
    s.max_input_chars = count(m, "max_input_chars");
    if ((s.schema == gateway_schema) != (s.http.reach == ServiceReach::gateway))
        refuse(m.where(), "a gateway goes with schema " + gateway_schema + ", and only with it");
    s.record = fields({{"endpoint", s.http.endpoint},
                       {"approved_addresses", strings(s.http.approved_addresses)},
                       {"allow_plaintext", s.http.allow_plaintext},
                       {"allow_plaintext_credentials", s.http.allow_plaintext_credentials},
                       {"authorization", s.http.authorization},
                       {"model_id", s.model_id},
                       {"revision", s.revision},
                       {"served_model", s.served_model},
                       {"timeout_seconds", s.http.timeout_seconds},
                       {"max_request_bytes", s.http.max_request_bytes},
                       {"max_response_bytes", s.http.max_response_bytes},
                       {"max_header_bytes", s.http.max_header_bytes},
                       {"require_usage", s.require_usage},
                       {"max_input_chars", s.max_input_chars}});
    if (s.http.reach == ServiceReach::gateway) {
        auto gateway = fields({{"schema", "ghimera.self-hosted-gateway/1"}, {"origin", s.http.gateway_origin}});
        if (s.http.gateway_shared) gateway.set("address_scope", "global_or_shared");
        s.record.set("gateway", gateway);
    }
    s.record.set("schema", s.schema);
}

ContextRules read_context(strict::Model& parent, json::Value& record) {
    const auto* raw = parent.get("context");
    if (!raw) refuse(parent.where() + ".context", "is required");
    strict::Model m(*raw, parent.where() + ".context");
    m.literal("schema", "", {"chimera.evidence-context/1"}, true);
    ContextRules rules;
    rules.max_documents = count(m, "max_documents");
    rules.max_chars = count(m, "max_chars");
    rules.window_chars = count(m, "window_chars");
    rules.max_windows_per_document = count(m, "max_windows_per_document");
    rules.overlap_chars = count(m, "overlap_chars", 0);
    m.finish();
    if (rules.overlap_chars >= rules.window_chars || rules.window_chars > rules.max_chars)
        refuse(m.where(), "overlap_chars is below window_chars, and window_chars is at most max_chars");
    record.set("context", m.out());
    return rules;
}

}  // namespace

json::Value AiService::identity() const {
    return fields({{"model_id", model_id}, {"revision", revision}, {"location", "self_hosted"}});
}

ModelService read_model_service(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    ModelService s;
    s.schema = m.literal("schema", "", {"chimera.model-service/1", "chimera.model-service/2", "chimera.model-service/3"}, true);
    read_common(m, s, "/chat/completions", "chimera.model-service/3", false);
    s.max_output_tokens = count(m, "max_output_tokens");
    s.temperature = number(m, "temperature", 0, true, 2);
    s.top_p = number(m, "top_p", 0, false, 1);
    s.response_format = m.literal("response_format", "", {"json_object", "json_schema"}, true);
    s.template_ids = m.literal("citation_format", "full", {"full", "template_ids"}) == "template_ids";
    s.record.set("max_output_tokens", s.max_output_tokens);
    s.record.set("temperature", s.temperature);
    s.record.set("top_p", s.top_p);
    s.record.set("response_format", s.response_format);
    if (s.template_ids) s.record.set("citation_format", "template_ids");
    if (const auto* wanted = m.get("generation")) {
        strict::Model g(*wanted, where + ".generation");
        auto kept = fields({{"schema", g.literal("schema", "", {"ghimera.local-generation/1"}, true)}});
        if ((g.get("reasoning_effort") == nullptr) == (g.get("enable_thinking") == nullptr))
            refuse(g.where(), "names one of reasoning_effort and enable_thinking");
        if (g.get("reasoning_effort")) {
            const auto effort = g.literal("reasoning_effort", "", {"low", "medium", "high"});
            kept.set("reasoning_effort", effort);
            s.generation = fields({{"reasoning_effort", effort}});
        } else {
            const bool thinking = g.boolean("enable_thinking", false);
            kept.set("enable_thinking", thinking);
            s.generation = fields({{"chat_template_kwargs", fields({{"enable_thinking", thinking}})}});
        }
        g.finish();
        s.record.set("generation", kept);
    }
    if (s.schema != "chimera.model-service/3" && (s.schema == "chimera.model-service/2") == s.generation.is_null())
        refuse(where, "generation goes with schema chimera.model-service/2 or /3, and /2 needs it");
    s.context = read_context(m, s.record);
    m.finish();
    return s;
}

EmbeddingService read_embedding_service(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    EmbeddingService s;
    s.schema = m.literal("schema", "", {"chimera.embedding-service/1", "chimera.embedding-service/2"}, true);
    read_common(m, s, "/embeddings", "chimera.embedding-service/2", true);
    s.dimensions = count(m, "dimensions");
    s.request_dimensions = flag(m, "request_dimensions");
    s.max_batch_texts = count(m, "max_batch_texts");
    s.max_text_chars = count(m, "max_text_chars");
    s.text_prefix = m.str("text_prefix", "", true);
    m.finish();
    if (static_cast<long long>(py_len(s.text_prefix)) >= s.max_text_chars) refuse(where + ".text_prefix", "leaves no room within max_text_chars");
    for (const auto* key : {"dimensions", "request_dimensions", "max_batch_texts", "max_text_chars", "text_prefix"}) s.record.set(key, *m.out().find(key));
    return s;
}

const ModelService& ModelBindings::role(const std::string& name) const {
    if (name == "planner") return planner;
    if (name == "analyst") return analyst;
    if (name == "reviewer") return reviewer;
    if (name == "judge") return judge;
    throw std::invalid_argument("there is no AI role " + name);
}

void ModelBindings::require_distinct_reviewer() const {
    if (analyst.model_id == reviewer.model_id && analyst.revision == reviewer.revision)
        refuse("models.reviewer", "is another model than models.analyst (research.require_distinct_reviewer)");
}

ModelBindings read_model_bindings(const json::Value& raw, const std::string& where) {
    strict::Model m(raw, where);
    m.literal("schema", "", {"chimera.model-bindings/1"}, true);
    const auto one = [&](const char* role) {
        const auto* table = m.get(role);
        if (!table) refuse(where + "." + role, "is required");
        return read_model_service(*table, where + "." + role);
    };
    ModelBindings bindings{one("planner"), one("analyst"), one("reviewer"), one("judge")};
    m.finish();
    return bindings;
}

void refuse_removed(const json::Value& raw, const std::vector<std::string>& names, const std::string& where) {
    for (const auto& name : names)
        if (raw.has(name)) refuse(where.empty() ? name : where + "." + name, "is gone: a run has no spending limits any more; delete the key");
}

}  // namespace ghn::ai
