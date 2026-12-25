// The two kinds of AI server a run talks to, over the private service wire: chat completions for the
// four roles, and embeddings. Each call is checked before and after, and leaves a full record of
// itself whether or not it gave anything. Nothing here falls back to another server or model.
#pragma once
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "ai.hpp"
#include "model_config.hpp"

namespace ghn::ai {

// The body of a request as it is sent. Throws AiError bound_exceeded, before anything is, when its text or its
// bytes are over a limit; `max_input_chars` is the run's own, when it is lower than the server's.
std::string model_request(const ModelService& service, const std::vector<ModelMessage>& messages, const json::Value& schema,
                          const std::string& operation, long long max_input_chars = 0);

class ModelClient : public AiModel {
public:
    // `max_input_chars`: the run's own limit on a request's text, when it is lower than the server's.
    ModelClient(ModelService service, ServiceWire& wire, long long max_input_chars = 0, std::function<bool()> cancelled = {});
    ModelReply ask(const std::vector<ModelMessage>& messages, const json::Value& schema, const std::string& operation) override;
    std::string identity() const override;
    const ModelService& service() const { return service_; }

private:
    ModelService service_;
    ServiceWire& wire_;
    long long max_input_chars_;
    std::function<bool()> cancelled_;
};

struct EncodingBatch {
    std::vector<std::vector<double>> vectors;  // in the order of the texts
    json::Value call;                          // chimera.encoding-call/1

    json::Value json() const;
    void check(const EmbeddingService& service) const;  // throws std::invalid_argument
    static EncodingBatch from(const json::Value& record);
};

// Encodes one batch of texts with one server, or throws AiCallError.
class BatchEncoder {
public:
    virtual ~BatchEncoder() = default;
    virtual const EmbeddingService& service() const = 0;
    virtual EncodingBatch encode_batch(const std::vector<std::string>& texts) = 0;
};

class EmbeddingClient : public BatchEncoder {
public:
    EmbeddingClient(EmbeddingService service, ServiceWire& wire, std::function<bool()> cancelled = {});
    const EmbeddingService& service() const override { return service_; }
    EncodingBatch encode_batch(const std::vector<std::string>& texts) override;

private:
    EmbeddingService service_;
    ServiceWire& wire_;
    std::function<bool()> cancelled_;
};

// The request one batch makes: its bytes are what a log of encoding calls is keyed by.
std::string encoding_request(const EmbeddingService& service, const std::vector<std::string>& texts);
// The record of a call as far as it is known before an answer; `outcome` is refused until there is one.
json::Value encoding_record(const EmbeddingService& service, const std::vector<std::string>& texts, const std::string& request);
long long encoding_chars(const EmbeddingService& service, const std::vector<std::string>& texts);
// Texts split into batches the server takes, each with the place of its first text.
std::vector<std::pair<size_t, std::vector<std::string>>> encoding_batches(const EmbeddingService& service, const std::vector<std::string>& texts);

// The store's and the searches' Encoder over such servers: any number of texts, in batches, with retries.
class ServiceEncoder : public Encoder {
public:
    ServiceEncoder(BatchEncoder& passages, BatchEncoder& queries, RetryPolicy retry, std::function<void(double)> sleep);
    std::vector<std::vector<float>> encode(const std::vector<std::string>& texts, bool query) override;
    size_t dimensions() const override;
    std::string identity() const override;
    json::Value last_call() const override { return last_; }

private:
    BatchEncoder &passages_, &queries_;
    RetryPolicy retry_;
    std::function<void(double)> sleep_;
    json::Value last_;
};

}  // namespace ghn::ai
