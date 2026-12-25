#pragma once
// What the parts that use AI servers ask of them. The servers stay outside; tests put doubles here.
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

struct AiError : std::runtime_error {
    std::string code;  // one of the refusal reasons, like model_unavailable or model_output_invalid
    AiError(std::string reason, const std::string& detail) : std::runtime_error(detail), code(std::move(reason)) {}
};

// A call that was made and gave nothing usable. Its record is kept all the same.
struct AiCallError : AiError {
    json::Value evidence;
    bool transient;  // the server was busy or away, so the same call may be made again
    AiCallError(std::string reason, const std::string& detail, json::Value record, bool again = false)
        : AiError(std::move(reason), detail), evidence(std::move(record)), transient(again) {}
};

// The recipe allows no more failures of this kind, so the run ends here.
struct RunStops : AiError {
    using AiError::AiError;
};

// Turns texts into vectors, one for each text, in order.
class Encoder {
public:
    virtual ~Encoder() = default;
    virtual std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool query) = 0;
    virtual size_t dimensions() const = 0;
    virtual std::string identity() const = 0;  // digest of model, revision and settings
    // How the last call went on the wire, for whoever keeps a record of it: status, response_sha256,
    // response_bytes and usage. Null when no answer came or nobody noted it.
    virtual json::Value last_call() const { return {}; }
};

struct ModelMessage {
    std::string role, content;
};

struct ModelReply {
    json::Value value;     // the reply, already held to the schema that was asked for
    std::string text;      // as received
    json::Value evidence;  // the attempt's record: digests, tokens, times, model
};

// One AI role (planner, analyst, reviewer, judge): asks for a reply in a strict shape, or throws AiError.
class AiModel {
public:
    virtual ~AiModel() = default;
    virtual ModelReply ask(const std::vector<ModelMessage>& messages, const json::Value& schema, const std::string& operation) = 0;
    virtual std::string identity() const = 0;
};

}  // namespace ghn
