#include "local_rerank.hpp"

#ifdef GHN_ONNX
#include <onnxruntime_cxx_api.h>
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

#ifndef GHN_ONNX
std::unique_ptr<PassageReranker> local_reranker(const RerankPolicy&) {
    throw CorpusError("native reranking needs a build with GHN_ONNX");
}
int rank_helper(const std::vector<std::string>&) { return 2; }
#else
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

std::string artifact(const RerankPolicy& policy, const char* field) {
    const auto name = required(policy.record, "onnx").str(field);
    for (const auto& file : policy.artifacts) if (file.path == name) {
        auto bytes = read_file(policy.model_directory + "/" + name);
        if (static_cast<long long>(bytes.size()) > policy.max_artifact_bytes || sha256_hex(bytes) != file.sha256)
            throw CorpusError("reranking artifact changed");
        return bytes;
    }
    throw CorpusError("undeclared reranking artifact");
}

class SequenceModel final : public PairModel {
    Ort::Env env_{ORT_LOGGING_LEVEL_FATAL, "ghimera-ranking"};
    Ort::Session session_{nullptr};
    WordPiece words_;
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
        : words_(artifact(policy, "tokenizer_file")), config_(required(policy.record, "onnx")) {
        if (config_.str("onnxruntime_version") != OrtGetApiBase()->GetVersionString())
            throw CorpusError("ONNX Runtime version differs from the approved version");
        if (words_.id(config_.str("pad_token")) != config_.integer("pad_id"))
            throw CorpusError("the padding id differs from the vocabulary");
        const auto bytes = artifact(policy, "model_file");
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

    std::vector<long long> token_lengths(const std::string& query, const std::vector<std::string>& texts) override {
        const size_t prefix = words_.encode(query).size() + 3;
        std::vector<long long> lengths;
        for (const auto& text : texts) lengths.push_back(static_cast<long long>(prefix + words_.encode(text).size()));
        return lengths;
    }

    std::vector<double> predict(const std::string& query, const std::vector<std::string>& texts) override {
        Tokens head = words_.encode(query);
        head.insert(head.begin(), words_.id("[CLS]"));
        head.push_back(words_.id("[SEP]"));
        size_t width = 0;
        std::vector<Tokens> tails;
        for (const auto& text : texts) {
            auto& tail = tails.emplace_back(words_.encode(text));
            tail.push_back(words_.id("[SEP]"));
            width = std::max(width, head.size() + tail.size());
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
            for (const auto& tail : tails) {
                const size_t n = head.size() + tail.size();
                std::fill_n(row, width, pad);
                auto* first = row + (config_.str("padding_direction") == "left" ? width - n : 0);
                if (source == "ids") {
                    std::copy(head.begin(), head.end(), first);
                    std::copy(tail.begin(), tail.end(), first + head.size());
                } else {
                    std::fill_n(first, head.size(), source == "type_ids" ? 0 : 1);
                    std::fill_n(first + head.size(), tail.size(), 1);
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
    return std::make_unique<Local>(policy);
}

int rank_helper(const std::vector<std::string>& args) {
    if (args.size() != 2) return 2;
    SealLimits limits;
    limits.memory_mib = std::stoll(args[0]);
    limits.cpu_seconds = std::stoi(args[1]);
    std::unique_ptr<SequenceModel> model;
    RerankPolicy policy;
    return serve_sealed(limits, {"prepare", "rank"}, [&](const std::string& op, const Value& row) {
        try {
            if (op == "prepare" && !model) {
                policy = read_rerank_policy(required(row, "policy"), "reranking");
                if (policy.runtime != kNativeRank) throw CorpusError("wrong reranking runtime");
                model = std::make_unique<SequenceModel>(policy);
                return Value::object();
            }
            if (op != "rank" || !model) throw CorpusError("ranker needs preparation");
            const auto request = read_rerank_request(required(row, "request"));
            if (!(request.policy == policy)) throw CorpusError("unexpected reranking policy");
            return object({{"result", score_pairs(request, *model)}});
        } catch (const CorpusError&) {
            throw;
        } catch (const std::exception&) {
            throw CorpusError("cannot execute approved ONNX ranker, verify model and limits");
        }
    });
}
#endif
}  // namespace ghn::corpus
