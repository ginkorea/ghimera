#include "ai_client.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <set>

#include "ai_texts.hpp"
#include "record_json.hpp"
#include "reply_shape.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

using Clock = std::chrono::steady_clock;

double since(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }

long long chars(const std::string& text) { return static_cast<long long>(py_len(text)); }

struct Refusal {
    std::string code, detail, contract;  // contract: which of our own checks the reply failed, if one did
};

Refusal over(const std::string& bound, long long used, long long limit) {
    return {"bound_exceeded", "input bound " + bound + " exceeded: " + std::to_string(used) + " over limit " + std::to_string(limit), ""};
}

bool counts(const json::Value* v) { return v && v->is_int() && v->as_int() >= 0; }

// Token counts as the server gave them, null when it gave none, nothing when they do not add up.
std::optional<json::Value> usage_of(const json::Value& reply, bool generates) {
    const auto* usage = reply.find("usage");
    if (!usage || usage->is_null()) return json::Value();
    const auto *prompt = usage->find("prompt_tokens"), *made = usage->find("completion_tokens"), *total = usage->find("total_tokens");
    if (!counts(prompt) || !counts(total) || (generates ? !counts(made) : made && !(*made == json::Value(0)))) return {};
    if (total->as_int() != prompt->as_int() + (generates ? made->as_int() : 0)) return {};
    if (!generates) return fields({{"prompt_tokens", *prompt}, {"total_tokens", *total}, {"completion_tokens", 0}});
    return fields({{"prompt_tokens", *prompt}, {"completion_tokens", *made}, {"total_tokens", *total}});
}

bool said_something(const json::Value* v) {
    if (!v || v->is_null()) return false;
    if (v->is_bool()) return v->as_bool();
    if (v->is_number()) return v->as_number() != 0;
    return v->is_string() ? !v->as_string().empty() : v->size() > 0;
}

bool text_or_null(const json::Value* v) { return v && (v->is_string() || v->is_null()); }

// Whether the body has the parts of a chat completion this client reads; anything more is ignored.
bool completion_envelope(const json::Value& reply) {
    const auto *id = reply.find("id"), *model = reply.find("model"), *choices = reply.find("choices");
    if (!id || !id->is_string() || !model || !model->is_string() || !choices || !choices->is_array()) return false;
    return std::all_of(choices->as_array().begin(), choices->as_array().end(), [](const auto& choice) {
        const auto *index = choice.find("index"), *finish = choice.find("finish_reason"), *message = choice.find("message");
        return counts(index) && finish && finish->is_string() && message && message->is_object() && message->str("role") == "assistant" &&
               text_or_null(message->find("content")) && (!message->has("refusal") || text_or_null(message->find("refusal")));
    });
}

json::Value completion_shape(const json::Value& reply, const std::string& expected) {
    const auto& choices = reply.find("choices")->as_array();
    auto out = fields({{"schema", "ghimera.completion-shape/1"}, {"choices", choices.size()}, {"model_matches", reply.str("model") == expected},
                       {"finish_reason", {}}, {"final_content", {}}, {"refusal_present", {}}, {"reasoning_present", {}}});
    if (choices.size() != 1) return out;
    static const std::set<std::string> known{"stop", "length", "content_filter", "tool_calls", "function_call"};
    const auto finish = choices[0].str("finish_reason");
    const auto& message = *choices[0].find("message");
    const auto& content = *message.find("content");
    const auto* refusal = message.find("refusal");
    out.set("finish_reason", known.contains(finish) ? finish : "other");
    out.set("final_content", content.is_null() ? "missing" : content.as_string().empty() ? "empty" : "present");
    out.set("refusal_present", refusal && !refusal->is_null());
    out.set("reasoning_present", said_something(message.find("reasoning")) || said_something(message.find("reasoning_content")));
    return out;
}

std::optional<json::Value> parsed(const std::string& body) {
    if (utf8_sanitize(body) != body) return {};
    try { return json::parse(body); } catch (const std::exception&) { return {}; }
}

// The Python core's name of the reply, which the server is told with the schema.
std::string reply_name(const std::string& operation, const json::Value& schema) {
    if (operation == "assessment") return "Assessment";
    return operation == "answer" ? "AnswerDraft" : schema.str("title");
}

std::string answered(int status) { return "HTTP " + std::to_string(status); }

}  // namespace

std::string model_request(const ModelService& service, const std::vector<ModelMessage>& messages, const json::Value& schema,
                          const std::string& operation, long long max_input_chars) {
    const auto held = [](const std::string& bound, long long used, long long limit) {
        if (used <= limit) return;
        const auto why = over(bound, used, limit);
        throw AiError(why.code, why.detail);
    };
    long long input_chars = 0;
    json::Array said;
    for (const auto& message : messages) {
        input_chars += chars(message.content);
        said.push_back(fields({{"role", message.role}, {"content", message.content}}));
    }
    held("model max_input_chars", input_chars, max_input_chars ? std::min(max_input_chars, service.max_input_chars) : service.max_input_chars);
    auto format = fields({{"type", service.response_format}});
    if (service.response_format == "json_schema")
        format.set("json_schema", fields({{"name", reply_name(operation, schema)}, {"schema", schema}, {"strict", true}}));
    auto request = fields({{"model", service.served_model}, {"messages", said}, {"stream", false}, {"max_tokens", service.max_output_tokens},
                           {"temperature", service.temperature}, {"top_p", service.top_p}, {"response_format", format}});
    if (service.generation.is_object())
        for (const auto& [name, value] : service.generation.members()) request.set(name, value);
    auto body = json::dump(request);
    held("model max_request_bytes", static_cast<long long>(body.size()), service.http.max_request_bytes);
    return body;
}

ModelClient::ModelClient(ModelService service, ServiceWire& wire, long long max_input_chars, std::function<bool()> cancelled)
    : service_(std::move(service)), wire_(wire),
      max_input_chars_(max_input_chars),
      cancelled_(std::move(cancelled)) {}

std::string ModelClient::identity() const { return record_digest(service_.record); }

ModelReply ModelClient::ask(const std::vector<ModelMessage>& messages, const json::Value& schema, const std::string& operation) {
    const auto started = Clock::now();
    long long input_chars = 0;
    for (const auto& message : messages) input_chars += chars(message.content);
    std::string body;
    ServiceResponse response;
    bool have_response = false;
    json::Value usage, completion;
    const auto record = [&](const std::string& outcome, const std::string& contract) {
        const auto none = sha256_hex("");
        auto out = fields({{"schema", "chimera.model-call/1"}, {"service", service_.record}, {"task", operation}, {"prompt_revision", ""},
                           {"request_sha256", sha256_hex(body)}, {"response_sha256", sha256_hex(response.body)},
                           {"response_bytes", response.body.size()}, {"status", have_response ? json::Value(response.status) : json::Value()},
                           {"latency_seconds", since(started)}, {"usage", usage}, {"input_chars", input_chars}, {"context_sha256", none},
                           {"selected_spans", json::Array{}}, {"omitted_document_ids", json::Array{}}, {"omitted_chars", 0}, {"outcome", outcome}});
        if (!completion.is_null()) out.set("completion", completion);
        if (!contract.empty()) out.set("output_contract_failure", fields({{"schema", "ghimera.model-output-contract/1"}, {"reason", contract}}));
        return out;
    };
    const auto refuse = [&](const Refusal& why, bool transient = false) -> AiCallError {
        return {why.code, why.detail, record("refused", why.contract), transient};
    };

    try {
        body = model_request(service_, messages, schema, operation, max_input_chars_);
    } catch (const AiError& e) {
        throw refuse({e.code, e.what(), ""});
    }

    try {
        ServiceRequest call;
        call.body = body;
        call.cancelled = cancelled_;
        response = wire_.send(service_.http, call);
        have_response = true;
    } catch (const ServiceError& e) {
        response.status = e.status();
        have_response = e.status() != 0;
        if (cancelled_ && cancelled_()) throw AiCallError("model_unavailable", "the call was cancelled", record("cancelled", ""));
        throw refuse({"model_unavailable", std::string("model transport failed: ") + e.what(), ""}, e.transient());
    }
    if (static_cast<long long>(response.body.size()) > service_.http.max_response_bytes)
        throw refuse({"adapter_contract", "the model's answer is over max_response_bytes", "response_too_large"});
    if (response.status != 200 || response.content_type() != "application/json")
        throw refuse({"model_unavailable", "model answered " + answered(response.status), ""}, transient_status(response.status));
    const auto reply = parsed(response.body);
    const auto tokens = reply ? usage_of(*reply, true) : std::nullopt;
    if (!reply || !tokens || !completion_envelope(*reply))
        throw refuse({"model_unavailable", "model answered HTTP 200 with something that is no chat completion", "invalid_completion_envelope"});
    usage = *tokens;
    completion = completion_shape(*reply, service_.served_model);
    const auto& choices = reply->find("choices")->as_array();
    if (reply->str("model") != service_.served_model || choices.size() != 1 || choices[0].integer("index") != 0 ||
        choices[0].str("finish_reason") != "stop" || completion.find("refusal_present")->as_bool() || completion.str("final_content") == "missing" ||
        (service_.require_usage && usage.is_null()))
        throw refuse({"model_unavailable", "model answered HTTP 200 with a completion that was refused: another model, a cut-off or refused reply, or no token counts", ""});

    const auto content = choices[0].find("message")->str("content");
    auto value = parsed(content);
    if (!value) throw refuse({"model_unavailable", "the model's reply is not JSON", "invalid_final_payload"});
    if (const auto* call = value->find("model_call")) {
        if (!call->is_null()) throw refuse({"adapter_contract", "the model's reply claims a call record of its own", "model_claimed_telemetry"});
        value->erase("model_call");
    }
    // As in the Python core, two replies may differ from the schema shown: a reading may leave fields out or
    // say "reject" as readings once did, and a plan may write out that it names nothing in the graph.
    const auto& held_to = operation == "verdict" ? reply_schema("DocumentReading+accepted") : operation == "plan" ? reply_schema("ResearchPlan+graph") : schema;
    if (const auto fault = shape_fault(*value, held_to); !fault.empty()) throw refuse({"model_unavailable", "the model's reply has the wrong shape: " + fault, "invalid_final_payload"});
    return {std::move(*value), content, record("success", "")};
}

// ── embeddings ──

json::Value EncodingBatch::json() const {
    auto list = json::Value::array();
    for (const auto& vector : vectors) {
        auto one = json::Value::array();
        for (const auto x : vector) one.push(x);
        list.push(std::move(one));
    }
    return fields({{"vectors", list}, {"call", call}});
}

EncodingBatch EncodingBatch::from(const json::Value& record) {
    EncodingBatch out;
    for (const auto& vector : record.find("vectors")->as_array()) {
        auto& one = out.vectors.emplace_back();
        for (const auto& x : vector.as_array()) one.push_back(x.as_number());
    }
    out.call = *record.find("call");
    return out;
}

void EncodingBatch::check(const EmbeddingService& service) const {
    if (call.str("outcome") != "success" || vectors.size() != call.find("input_sha256")->size())
        throw std::invalid_argument("an encoding gives one vector for each text");
    for (const auto& vector : vectors) {
        if (static_cast<long long>(vector.size()) != service.dimensions) throw std::invalid_argument("a vector has another size than dimensions says");
        if (!std::all_of(vector.begin(), vector.end(), [](double x) { return std::isfinite(x); }) ||
            std::all_of(vector.begin(), vector.end(), [](double x) { return x == 0; }))
            throw std::invalid_argument("a vector is all zeros or not finite");
    }
}

long long encoding_chars(const EmbeddingService& service, const std::vector<std::string>& texts) {
    long long total = 0;
    for (const auto& text : texts) total += chars(service.text_prefix) + chars(text);
    return total;
}

std::string encoding_request(const EmbeddingService& service, const std::vector<std::string>& texts) {
    json::Array input;
    for (const auto& text : texts) input.push_back(service.text_prefix + text);
    auto request = fields({{"model", service.served_model}, {"input", input}, {"encoding_format", "float"}});
    if (service.request_dimensions) request.set("dimensions", service.dimensions);
    return json::dump(request);
}

json::Value encoding_record(const EmbeddingService& service, const std::vector<std::string>& texts, const std::string& request) {
    json::Array digests;
    for (const auto& text : texts) digests.push_back(sha256_hex(service.text_prefix + text));
    return fields({{"schema", "chimera.encoding-call/1"}, {"service", service.record}, {"request_sha256", sha256_hex(request)},
                   {"response_sha256", sha256_hex("")}, {"response_bytes", 0}, {"input_sha256", digests},
                   {"input_chars", encoding_chars(service, texts)}, {"status", {}}, {"latency_seconds", 0.0}, {"usage", {}},
                   {"outcome", "refused"}, {"telemetry", "observed"}});
}

std::vector<std::pair<size_t, std::vector<std::string>>> encoding_batches(const EmbeddingService& service, const std::vector<std::string>& texts) {
    std::vector<std::pair<size_t, std::vector<std::string>>> out;
    long long size = 0;
    for (size_t i = 0; i < texts.size(); ++i) {
        const auto one = encoding_chars(service, {texts[i]});
        const auto most = std::min(service.max_text_chars, service.max_input_chars);
        if (one > most) {
            const auto why = over("encoder max_text_chars/max_input_chars", one, most);
            throw AiError(why.code, why.detail);
        }
        if (out.empty() || static_cast<long long>(out.back().second.size()) >= service.max_batch_texts || size + one > service.max_input_chars) {
            out.push_back({i, {}});
            size = 0;
        }
        out.back().second.push_back(texts[i]);
        size += one;
    }
    return out;
}

EmbeddingClient::EmbeddingClient(EmbeddingService service, ServiceWire& wire, std::function<bool()> cancelled)
    : service_(std::move(service)), wire_(wire), cancelled_(std::move(cancelled)) {}

EncodingBatch EmbeddingClient::encode_batch(const std::vector<std::string>& texts) {
    if (texts.empty() || std::any_of(texts.begin(), texts.end(), [](const auto& text) { return py_strip(text).empty(); }))
        throw AiError("adapter_contract", "an encoder is given texts, none of them empty");
    const auto started = Clock::now();
    auto call = encoding_record(service_, texts, "");
    const auto refuse = [&](const std::string& code, const std::string& detail, bool transient = false) -> AiCallError {
        call.set("latency_seconds", since(started));
        return {code, detail, call, transient};
    };
    const bool too_long = std::any_of(texts.begin(), texts.end(), [&](const auto& text) { return encoding_chars(service_, {text}) > service_.max_text_chars; });
    if (too_long || static_cast<long long>(texts.size()) > service_.max_batch_texts || call.integer("input_chars") > service_.max_input_chars)
        throw refuse("bound_exceeded", "encoder batch of " + std::to_string(texts.size()) + " texts / " + std::to_string(call.integer("input_chars")) +
                                           " chars exceeds max_batch_texts, max_input_chars or max_text_chars");
    ServiceRequest request;
    request.body = encoding_request(service_, texts);
    request.cancelled = cancelled_;
    call.set("request_sha256", sha256_hex(request.body));
    if (static_cast<long long>(request.body.size()) > service_.http.max_request_bytes)
        throw refuse("bound_exceeded", over("encoder max_request_bytes", static_cast<long long>(request.body.size()), service_.http.max_request_bytes).detail);
    ServiceResponse response;
    try {
        response = wire_.send(service_.http, request);
    } catch (const ServiceError& e) {
        if (e.status()) call.set("status", e.status());
        if (cancelled_ && cancelled_()) {
            call.set("outcome", "cancelled");
            throw refuse("model_unavailable", "the call was cancelled");
        }
        throw refuse("model_unavailable", std::string("encoder transport failed: ") + e.what(), e.transient());
    }
    call.set("status", response.status);
    call.set("response_sha256", sha256_hex(response.body));
    call.set("response_bytes", response.body.size());
    if (static_cast<long long>(response.body.size()) > service_.http.max_response_bytes) throw refuse("adapter_contract", "the encoder's answer is over max_response_bytes");
    if (response.status != 200 || response.content_type() != "application/json")
        throw refuse("model_unavailable", "encoder answered " + answered(response.status), transient_status(response.status));

    const auto bad = [&] { return refuse("model_unavailable", "encoder answered HTTP 200 with a refused envelope"); };
    const auto reply = parsed(response.body);
    const auto* data = reply ? reply->find("data") : nullptr;
    const auto tokens = reply ? usage_of(*reply, false) : std::nullopt;
    if (!data || !data->is_array() || !tokens || reply->str("object") != "list") throw bad();
    call.set("usage", *tokens);
    if (reply->str("model") != service_.served_model || data->size() != texts.size() || (service_.require_usage && tokens->is_null())) throw bad();
    EncodingBatch out;
    out.vectors.resize(texts.size());
    for (const auto& item : data->as_array()) {  // entries may come in any order: the index says whose each is
        const auto index = static_cast<size_t>(item.integer("index", -1));
        const auto* vector = item.find("embedding");
        if (index >= texts.size() || !out.vectors[index].empty() || item.str("object") != "embedding" || !vector || !vector->is_array() || vector->size() == 0) throw bad();
        for (const auto& x : vector->as_array()) {
            if (!x.is_number()) throw bad();
            out.vectors[index].push_back(x.as_number());
        }
    }
    out.call = call;
    out.call.set("latency_seconds", since(started));
    out.call.set("outcome", "success");
    try { out.check(service_); } catch (const std::invalid_argument&) { throw bad(); }
    return out;
}

ServiceEncoder::ServiceEncoder(BatchEncoder& passages, BatchEncoder& queries, RetryPolicy retry, std::function<void(double)> sleep)
    : passages_(passages), queries_(queries), retry_(retry), sleep_(std::move(sleep)) {}

std::vector<std::vector<float>> ServiceEncoder::encode(const std::vector<std::string>& texts, bool query) {
    auto& encoder = query ? queries_ : passages_;
    std::vector<std::vector<float>> out;
    for (const auto& [_, batch] : encoding_batches(encoder.service(), texts)) {
        const auto& some = batch;
        last_ = {};
        try {
            auto made = retry_transient(retry_, [&] { return encoder.encode_batch(some); }, sleep_);
            for (const auto& vector : made.vectors) out.emplace_back(vector.begin(), vector.end());
            last_ = std::move(made.call);
        } catch (const AiCallError& e) {
            last_ = e.evidence;
            throw;
        }
    }
    return out;
}

size_t ServiceEncoder::dimensions() const { return static_cast<size_t>(passages_.service().dimensions); }

std::string ServiceEncoder::identity() const {
    return record_digest(json::Array{passages_.service().record, queries_.service().record});
}

}  // namespace ghn::ai
