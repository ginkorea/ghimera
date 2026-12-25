// Asking a model about one picture: the picture goes with the words in a chat completion, and the reply
// comes back as text, held to its shape by whoever asked. Two such models, one that proposes and one
// that checks, read the pages of scanned PDFs (page_transcriber.hpp) and pictures (picture_stage.hpp).
#pragma once
#include <functional>
#include <map>
#include <optional>
#include <string>

#include "ai.hpp"
#include "model_config.hpp"
#include "model_log.hpp"
#include "service.hpp"

namespace ghn::ai {

// Where a call to such a model is written down, besides the digests that its caller logs.
struct Written {
    ModelLog* log = nullptr;
    std::string phase, url;
};

class PictureModel {
public:
    // `spaced`: the request is written with spaces after commas, as the Python core's picture stage does,
    // so that requests and their digests are the same.
    PictureModel(ModelService service, ServiceWire& wire, bool spaced, std::function<bool()> cancelled = {})
        : service_(std::move(service)), wire_(wire), spaced_(spaced), cancelled_(std::move(cancelled)) {}

    struct Call {
        std::string request_sha256, response_sha256;  // the second is empty when nothing came back
        long long response_bytes = 0;
        json::Value usage, finish_reason;
        std::string outcome = "refused";  // success | refused | cancelled
        std::string content;
    };
    // Tells `sent` the request's digest before the call. Fills `call` as far as it got; throws AiError.
    // With `log` the call and its answer stand in the run's log as well, as one of `phase` about `url`.
    void ask(const std::string& prompt, const std::string& media_type, const std::string& picture, Call& call, const std::function<void(const std::string&)>& sent = {}, const Written& written = {}) const;
    const ModelService& service() const { return service_; }

private:
    ModelService service_;
    ServiceWire& wire_;
    bool spaced_;
    std::function<bool()> cancelled_;
};

// The instructions of the Python core, with the reply's shape: transcribe, transcribe_review, interpret,
// interpret_review.
const std::string& vision_text(const std::string& name);
std::string python_json(const json::Value& value);  // json.dumps(value)

}  // namespace ghn::ai
