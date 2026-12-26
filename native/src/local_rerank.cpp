#include "local_rerank.hpp"

#ifdef GHN_ONNX
#include <onnxruntime_cxx_api.h>
#endif
#ifdef GHN_TOKENIZERS
#include "safetensors.hpp"
#endif
#if defined(GHN_ONNX) || defined(GHN_TOKENIZERS)
#include <algorithm>
#include <array>
#include <map>
#include <utility>

#include "onnx_guard.hpp"
#include "sealed.hpp"
#include "util.hpp"
#include "worker.hpp"
#endif

namespace ghn::corpus {

#if !defined(GHN_ONNX) && !defined(GHN_TOKENIZERS)
std::unique_ptr<PassageReranker> local_reranker(const RerankPolicy&) {
    throw CorpusError("native reranking needs a build with GHN_ONNX or GHN_TOKENIZERS");
}
int rank_helper(const std::vector<std::string>&) { return 2; }
#else
std::string ranking_artifact(const RerankPolicy& policy, const std::string& name) {
    for (const auto& file : policy.artifacts) if (file.path == name) {
        auto bytes = read_file(policy.model_directory + "/" + name);
        if (static_cast<long long>(bytes.size()) > policy.max_artifact_bytes || sha256_hex(bytes) != file.sha256)
            throw CorpusError("reranking artifact changed");
        return bytes;
    }
    throw CorpusError("undeclared reranking artifact");
}

namespace {
using json::Value;
using Tokens = std::vector<int64_t>;

const Value& required(const Value& row, const char* key) {
    const auto* item = row.find(key);
    if (!item) throw CorpusError("incomplete reranking request");
    return *item;
}

// This is an explicit input recipe. Never interpret a Python tokenizer policy
// as this WordPiece vocabulary, even when the graph has the same weights.
class WordPiece {
    std::unordered_map<std::string, int64_t> ids_;
public:
    explicit WordPiece(const std::string& bytes) {
        if (utf8_sanitize(bytes) != bytes) throw CorpusError("invalid UTF-8 vocabulary");
        size_t from = 0;
        while (from < bytes.size()) {
            const size_t to = std::min(bytes.size(), bytes.find('\n', from));
            auto word = bytes.substr(from, to - from);
            if (!word.empty() && word.back() == '\r') word.pop_back();
            if (word.empty() || !ids_.emplace(word, static_cast<int64_t>(ids_.size())).second)
                throw CorpusError("empty or repeated vocabulary entry");
            from = to + 1;
        }
        for (const auto* key : {"[CLS]", "[SEP]", "[UNK]"}) id(key);
    }

    int64_t id(const std::string& word) const {
        const auto found = ids_.find(word);
        if (found == ids_.end()) throw CorpusError("missing special WordPiece token");
        return found->second;
    }

    Tokens encode(const std::string& text) const {
        Tokens out;
        std::string word;
        auto flush = [&] {
            if (word.empty()) return;
            const size_t start = out.size();
            size_t at = 0;
            if (py_len(word) <= 100) {
                while (at < word.size()) {
                    size_t end = word.size();
                    while (end > at) {
                        const auto part = (at ? "##" : "") + word.substr(at, end - at);
                        if (auto it = ids_.find(part); it != ids_.end()) {
                            out.push_back(it->second);
                            break;
                        }
                        do { --end; } while (end > at && (static_cast<unsigned char>(word[end]) & 0xc0) == 0x80);
                    }
                    if (end == at) break;
                    at = end;
                }
            }
            if (at < word.size()) {
                out.resize(start);
                out.push_back(id("[UNK]"));
            }
            word.clear();
        };
        for (const auto cp : utf8_decode(utf8_casefold(utf8_nfkc(text)))) {
            if (is_py_space(cp)) { flush(); continue; }
            const bool single = (cp >= 33 && cp <= 47) || (cp >= 58 && cp <= 64) ||
                (cp >= 91 && cp <= 96) || (cp >= 123 && cp <= 126) ||
                (cp >= 0x3400 && cp <= 0x9fff) || (cp >= 0x20000 && cp <= 0x2fa1f);
            if (single) flush();
            word += utf8_encode(cp);
            if (single) flush();
        }
        flush();
        return out;
    }
};

struct Pair {
    Tokens ids, types;
};

#ifdef GHN_TOKENIZERS
extern "C" {
void* ghn_tokenizer_open(const char*, size_t, const char*, size_t, uint32_t);
uint32_t ghn_tokenizer_max_id(const void*);
void ghn_tokenizer_close(void*);
size_t ghn_tokenizer_pair(const void*, const char*, size_t, const char*, size_t, int64_t*, int64_t*, size_t);
}
#endif

class TokenizedModel : public PairModel {
    std::optional<WordPiece> vocab_;
#ifdef GHN_TOKENIZERS
    std::unique_ptr<void, decltype(&ghn_tokenizer_close)> tokenizer_{nullptr, ghn_tokenizer_close};
#endif
    size_t limit_;
protected:
    explicit TokenizedModel(const RerankPolicy& policy) : limit_(policy.max_pair_tokens) {
        const auto& config = required(policy.record, policy.runtime == kWeightsRank ? "safetensors" : "onnx");
        const auto bytes = ranking_artifact(policy, config.str("tokenizer_file"));
        const auto pad = config.str("pad_token");
        const auto index = config.integer("pad_id");
        if (policy.runtime == kNativeRank) {
            vocab_.emplace(bytes);
            if (vocab_->id(pad) != index) throw CorpusError("the padding id differs from the vocabulary");
        } else {
#ifdef GHN_TOKENIZERS
            if (index <= UINT32_MAX)
                tokenizer_.reset(ghn_tokenizer_open(bytes.data(), bytes.size(), pad.data(), pad.size(), index));
            if (!tokenizer_) throw CorpusError("invalid tokenizer JSON or padding id");
#else
            throw CorpusError("tokenizer JSON needs a build with GHN_TOKENIZERS");
#endif
        }
    }

#ifdef GHN_TOKENIZERS
    uint32_t max_id() const { return ghn_tokenizer_max_id(tokenizer_.get()); }
#endif

    Pair encode(const std::string& query, const std::string& text) const {
        Pair pair;
        if (vocab_) {
            pair.ids = vocab_->encode(query);
            pair.ids.insert(pair.ids.begin(), vocab_->id("[CLS]"));
            pair.ids.push_back(vocab_->id("[SEP]"));
            pair.types.resize(pair.ids.size());
            const auto tail = vocab_->encode(text);
            pair.ids.insert(pair.ids.end(), tail.begin(), tail.end());
            pair.ids.push_back(vocab_->id("[SEP]"));
            pair.types.resize(pair.ids.size(), 1);
        } else {
#ifdef GHN_TOKENIZERS
            pair.ids.resize(limit_);
            pair.types.resize(limit_);
            auto n = ghn_tokenizer_pair(tokenizer_.get(), query.data(), query.size(), text.data(), text.size(),
                                        pair.ids.data(), pair.types.data(), limit_);
            if (!n || n > limit_) throw CorpusError("invalid pair or over reranking.max_pair_tokens");
            pair.ids.resize(n);
            pair.types.resize(n);
#endif
        }
        return pair;
    }

    std::vector<long long> token_lengths(const std::string& query, const std::vector<std::string>& texts) override {
        std::vector<long long> lengths;
        for (const auto& text : texts) lengths.push_back(static_cast<long long>(encode(query, text).ids.size()));
        return lengths;
    }
};

#ifdef GHN_TOKENIZERS
class DirectModel final : public TokenizedModel {
    std::unique_ptr<Classifier> classifier_;
public:
    explicit DirectModel(const RerankPolicy& policy)
        : TokenizedModel(policy), classifier_(load_classifier(policy)) {
        classifier_->validate(max_id(), encode("a", "b").types);
    }
    std::vector<double> predict(const std::string& query, const std::vector<std::string>& texts) override {
        std::vector<double> scores;
        for (const auto& text : texts) {
            const auto pair = encode(query, text);
            scores.push_back(classifier_->logit(pair.ids, pair.types));
        }
        return scores;
    }
};
#endif

#ifdef GHN_ONNX
class SequenceModel final : public TokenizedModel {
    Ort::Env env_{ORT_LOGGING_LEVEL_FATAL, "ghimera-ranking"};
    Ort::Session session_{nullptr};
    Value config_;
    std::vector<std::pair<std::string, std::string>> inputs_;

    void contract() {
        Ort::AllocatorWithDefaultOptions allocator;
        std::map<std::string, std::string> sources;
        for (const auto& row : required(config_, "input_bindings").as_array())
            sources[row.str("name")] = row.str("source");
        if (session_.GetInputCount() != sources.size() || session_.GetOutputCount() != 1)
            throw CorpusError("wrong number of ranker inputs or outputs");
        for (size_t i = 0; i < session_.GetInputCount(); ++i) {
            std::string name(session_.GetInputNameAllocated(i, allocator).get());
            auto type = session_.GetInputTypeInfo(i);
            const auto info = type.GetTensorTypeAndShapeInfo();
            if (!sources.contains(name) || info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
                info.GetShape() != std::vector<int64_t>{-1, -1})
                throw CorpusError("ranker needs declared dynamic int64 inputs");
            inputs_.emplace_back(name, sources.at(name));
        }
        auto type = session_.GetOutputTypeInfo(0);
        const auto info = type.GetTensorTypeAndShapeInfo();
        const auto shape = info.GetShape();
        if (config_.str("logit_output") != session_.GetOutputNameAllocated(0, allocator).get() ||
            info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
            (shape != std::vector<int64_t>{-1, 1} && shape != std::vector<int64_t>{-1}))
            throw CorpusError("ranker needs one float32 logit per pair");
    }

public:
    explicit SequenceModel(const RerankPolicy& policy)
        : TokenizedModel(policy), config_(required(policy.record, "onnx")) {
        if (config_.str("onnxruntime_version") != OrtGetApiBase()->GetVersionString())
            throw CorpusError("ONNX Runtime version differs from the approved version");
        const auto bytes = ranking_artifact(policy, config_.str("model_file"));
        require_standalone_model(bytes, config_.integer("max_graph_depth"), config_.integer("max_graph_messages"));
        Ort::SessionOptions options;
        options.SetExecutionMode(ORT_SEQUENTIAL).SetIntraOpNumThreads(static_cast<int>(policy.record.integer("cpu_threads")))
            .SetInterOpNumThreads(1).SetLogSeverityLevel(4);
        const std::map<std::string, GraphOptimizationLevel> levels{{"disabled", ORT_DISABLE_ALL}, {"basic", ORT_ENABLE_BASIC},
            {"extended", ORT_ENABLE_EXTENDED}, {"all", ORT_ENABLE_ALL}};
        options.SetGraphOptimizationLevel(levels.at(config_.str("graph_optimization")));
        if (!required(config_, "enable_cpu_mem_arena").as_bool()) options.DisableCpuMemArena();
        if (!required(config_, "enable_mem_pattern").as_bool()) options.DisableMemPattern();
        session_ = Ort::Session(env_, bytes.data(), bytes.size(), options);
        contract();
    }

    std::vector<double> predict(const std::string& query, const std::vector<std::string>& texts) override {
        size_t width = 0;
        std::vector<Pair> pairs;
        for (const auto& text : texts) {
            pairs.push_back(encode(query, text));
            width = std::max(width, pairs.back().ids.size());
        }
        Ort::AllocatorWithDefaultOptions allocator;
        const int64_t shape[] = {static_cast<int64_t>(texts.size()), static_cast<int64_t>(width)};
        std::vector<Ort::Value> values;
        std::vector<const char*> names;
        for (const auto& [name, source] : inputs_) {
            names.push_back(name.c_str());
            auto& tensor = values.emplace_back(Ort::Value::CreateTensor<int64_t>(allocator, shape, 2));
            auto* row = tensor.GetTensorMutableData<int64_t>();
            const auto pad = source == "ids" ? config_.integer("pad_id") : source == "type_ids" ? config_.integer("pad_type_id") : 0;
            for (const auto& pair : pairs) {
                const size_t n = pair.ids.size();
                std::fill_n(row, width, pad);
                auto* first = row + (config_.str("padding_direction") == "left" ? width - n : 0);
                if (source == "attention_mask") std::fill_n(first, n, 1);
                else {
                    const auto& values = source == "ids" ? pair.ids : pair.types;
                    std::copy(values.begin(), values.end(), first);
                }
                row += width;
            }
        }
        const auto output = config_.str("logit_output");
        const char* name = output.c_str();
        const auto result = session_.Run(Ort::RunOptions{nullptr}, names.data(), values.data(), values.size(), &name, 1);
        const auto info = result.at(0).GetTensorTypeAndShapeInfo();
        if (info.GetElementCount() != texts.size() || info.GetShape().at(0) != shape[0])
            throw CorpusError("wrong number of relevance scores");
        const auto* data = result[0].GetTensorData<float>();
        return {data, data + texts.size()};
    }
};

#endif

class Local final : public PassageReranker {
    RerankPolicy policy_;
    std::unique_ptr<Worker> worker_;
public:
    explicit Local(RerankPolicy policy) : policy_(std::move(policy)) {}
    const RerankPolicy& policy() const override { return policy_; }

    void prepare() override {
        if (worker_) return;
        if (!artifact_problem(policy_).empty()) throw CorpusError("reranking files differ from the approved manifest");
        const auto& config = policy_.record;
        SealedView view;
        for (const auto& file : policy_.artifacts) view.files.insert(policy_.model_directory + "/" + file.path);
        const auto cpu = static_cast<int>(std::ceil(policy_.timeout_seconds * static_cast<double>(config.integer("cpu_threads")))) + 1;
        auto argv = sealed_command(config.str("bubblewrap"), {"rank-helper", std::to_string(config.integer("max_memory_mb")), std::to_string(cpu)}, view);
        WorkerPool pool;
        pool.sealed = true;
        pool.directory = config.str("work_directory");
        auto child = std::make_unique<Worker>(argv, policy_.timeout_seconds, policy_.timeout_seconds, nullptr, pool);
        child->call("prepare", object({{"policy", config}}));
        worker_ = std::move(child);
    }

    Value score(const RerankRequest& request) override {
        if (!worker_ || !(request.policy == policy_)) throw CorpusError("ranker is not prepared for this policy");
        auto reply = worker_->call("rank", object({{"request", request.record}}));
        auto scores = required(reply, "result");
        check_scores(scores, request);
        return scores;
    }
};
}  // namespace

std::unique_ptr<PassageReranker> local_reranker(const RerankPolicy& policy) {
#ifndef GHN_ONNX
    if (policy.runtime != kWeightsRank) throw CorpusError("ONNX ranking requires GHN_ONNX");
#endif
#ifndef GHN_TOKENIZERS
    if (policy.runtime != kNativeRank) throw CorpusError("JSON tokenizer requires GHN_TOKENIZERS");
#endif
    return std::make_unique<Local>(policy);
}

int rank_helper(const std::vector<std::string>& args) {
    if (args.size() != 2) return 2;
    SealLimits limits;
    limits.memory_mib = std::stoll(args[0]);
    limits.cpu_seconds = std::stoi(args[1]);
    std::unique_ptr<PairModel> model;
    RerankPolicy policy;
    return serve_sealed(limits, {"prepare", "rank"}, [&](const std::string& op, const Value& row) {
        try {
            if (op == "prepare" && !model) {
                policy = read_rerank_policy(required(row, "policy"), "reranking");
#ifdef GHN_ONNX
                if (policy.runtime == kNativeRank || policy.runtime == kJsonRank)
                    model = std::make_unique<SequenceModel>(policy);
#endif
#ifdef GHN_TOKENIZERS
                if (policy.runtime == kWeightsRank) model = std::make_unique<DirectModel>(policy);
#endif
                if (!model) throw CorpusError("requested ranking runtime unavailable");
                return Value::object();
            }
            if (op != "rank" || !model) throw CorpusError("ranker needs preparation");
            const auto request = read_rerank_request(required(row, "request"));
            if (!(request.policy == policy)) throw CorpusError("unexpected reranking policy");
            return object({{"result", score_pairs(request, *model)}});
        } catch (const CorpusError&) {
            throw;
        } catch (const std::exception&) {
            throw CorpusError("cannot execute approved local ranker, verify model and limits");
        }
    });
}
#endif
}  // namespace ghn::corpus
