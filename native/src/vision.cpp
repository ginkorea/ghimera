#include "vision.hpp"

#include "record_json.hpp"
#include "refusals.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn::ai {

const std::string& vision_text(const std::string& name) {
    static const std::map<std::string, std::string> texts{
#include "vision_texts.inc"
    };
    return texts.at(name);
}

std::string python_json(const json::Value& value) { return json::dump(value, {.ensure_ascii = true, .space_after_separator = true}); }

void PictureModel::ask(const std::string& prompt, const std::string& media_type, const std::string& picture, Call& call, const std::function<void(const std::string&)>& sent, const Written& written) const {
    const auto over = [](const char* bound, size_t used, long long most) {
        if (static_cast<long long>(used) > most) throw AiError("bound_exceeded", bound_detail(bound, static_cast<double>(used), static_cast<double>(most)));
    };
    over("vision model max_input_chars", py_len(prompt), service_.max_input_chars);
    const auto content = json::Array{fields({{"type", "text"}, {"text", prompt}}), fields({{"type", "image_url"}, {"image_url", fields({{"url", "data:" + media_type + ";base64," + base64_encode(picture)}})}})};
    auto request = fields({{"model", service_.served_model}, {"messages", json::Array{fields({{"role", "user"}, {"content", content}})}}, {"max_tokens", service_.max_output_tokens},
                           {"temperature", service_.temperature}, {"top_p", service_.top_p}, {"response_format", fields({{"type", "json_object"}})}});
    if (service_.generation.is_object())
        for (const auto& [name, value] : service_.generation.members()) request.set(name, value);
    ServiceRequest wire;
    wire.body = json::dump(request, {.space_after_separator = spaced_});
    wire.cancelled = cancelled_;
    over("vision model max_request_bytes", wire.body.size(), service_.http.max_request_bytes);
    call.request_sha256 = sha256_hex(wire.body);
    if (sent) sent(call.request_sha256);
    ServiceResponse response;
    try {
        if (!written.log) response = wire_.send(service_.http, wire);
        else {
            auto answer = written.log->call({.phase = written.phase, .model = service_.identity(), .request = wire.body, .wire = true, .url = written.url}, [&] {
                auto came = wire_.send(service_.http, wire);
                return ModelAnswer{came.body, came.status, came.content_type()};
            });
            response.status = answer.status;
            response.headers["content-type"] = answer.content_type;
            response.body = std::move(answer.body);
        }
    } catch (const ServiceError& e) {
        const bool stopped = cancelled_ && cancelled_();
        if (stopped) call.outcome = "cancelled";
        throw AiError("model_unavailable", stopped ? "the call was cancelled" : std::string("model transport failed: ") + e.what());
    }
    call.response_sha256 = sha256_hex(response.body);
    call.response_bytes = static_cast<long long>(response.body.size());
    if (response.status != 200 || response.content_type() != "application/json" || call.response_bytes > service_.http.max_response_bytes)
        throw AiError("model_unavailable", "model answered HTTP " + std::to_string(response.status));
    const auto broken = [](const char* why) { return AiError("adapter_contract", std::string("the model's answer is no usable chat completion: ") + why); };
    json::Value reply;
    try { reply = json::parse(response.body); } catch (const std::exception&) { throw broken("not JSON"); }
    const auto* choices = reply.find("choices");
    if (reply.str("model") != service_.served_model || !choices || !choices->is_array() || choices->size() != 1) throw broken("another model, or not one choice");
    if (const auto* usage = reply.find("usage"); usage && usage->is_object()) {
        const auto *asked = usage->find("prompt_tokens"), *made = usage->find("completion_tokens"), *total = usage->find("total_tokens");
        for (const auto* one : {asked, made, total}) if (!one || !one->is_int() || one->as_int() < 0) throw broken("token counts");
        if (total->as_int() != asked->as_int() + made->as_int()) throw broken("token counts that do not add up");
        call.usage = fields({{"prompt_tokens", *asked}, {"completion_tokens", *made}, {"total_tokens", *total}});
    } else if (service_.require_usage) throw broken("no token counts");
    const auto& choice = choices->as_array()[0];
    const auto* message = choice.find("message");
    if (!choice.find("finish_reason") || !choice.find("finish_reason")->is_string() || !message || !message->is_object()) throw broken("no message");
    call.finish_reason = *choice.find("finish_reason");
    const auto* refusal = message->find("refusal");
    if (choice.str("finish_reason") != "stop" || (refusal && !refusal->is_null())) throw AiError("model_unavailable", "the model's reply was cut off or refused");
    const auto* said = message->find("content");
    if (!said || !said->is_string() || said->as_string().empty()) throw broken("no text");
    call.content = said->as_string();
    call.outcome = "success";
}

}  // namespace ghn::ai
