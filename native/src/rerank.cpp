#include "rerank.hpp"
#include "local_rerank.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <set>

#include "util.hpp"

namespace ghn::corpus {
namespace {

using strict::refuse;
constexpr char kTransformers[] = "transformers_sequence_classification/1", kOnnx[] = "onnx_sequence_classification/1";

bool artifact_path(const std::string& path) {
    for (const auto& part : split(path, '/'))
        if (part.empty() || part[0] == '.') return false;
    static const std::set<std::string> kinds{".json", ".txt", ".model", ".safetensors", ".onnx"};
    return kinds.count(std::filesystem::path(path).extension().string());
}

json::Value read_onnx(const json::Value& raw, const std::string& where, std::string& model, std::string& tokenizer, bool native, bool vocab) {
    Fields m(raw, where);
    if (native) {
        m.one_of("schema", {"ghimera.native-onnx/1"});
        m.filled("onnxruntime_version");
        if (!vocab) m.one_of("tokenizers_version", {"0.23.2"});
    } else {
        m.one_of("schema", {"ghimera.onnx-reranking-runtime/1"});
        for (const auto* key : {"onnx_version", "onnxruntime_version", "tokenizers_version", "numpy_version"}) m.filled(key);
    }
    model = m.text("model_file");
    tokenizer = m.text("tokenizer_file");
    if (!artifact_path(model) || !ends_with(model, ".onnx")) refuse(where + ".model_file", "is a .onnx file in model_directory");
    if (!artifact_path(tokenizer) || !ends_with(tokenizer, vocab ? ".txt" : ".json"))
        refuse(where + ".tokenizer_file", vocab ? "is a WordPiece vocabulary .txt in model_directory" : "is a .json file in model_directory");
    m.one_of("provider", {"CPUExecutionProvider"});
    auto bindings = json::Value::array();
    std::set<std::string> names, sources;
    const auto& rows = m.need("input_bindings");
    if (!rows.is_array()) refuse(where + ".input_bindings", "is a list of tables");
    for (const auto& row : rows.as_array()) {
        Fields b(row, where + ".input_bindings");
        names.insert(b.filled("name"));
        sources.insert(b.one_of("source", {"ids", "attention_mask", "type_ids"}));
        b.finish();
        bindings.push(b.out());
    }
    if (bindings.size() < 2 || names.size() != bindings.size() || sources.size() != bindings.size() || !sources.count("ids") || !sources.count("attention_mask"))
        refuse(where + ".input_bindings", "names ids and attention_mask, and type_ids at most once, each with its own input");
    m.put("input_bindings", std::move(bindings));
    m.one_of("input_dtype", {"int64"});
    m.filled("logit_output");
    m.one_of("output_dtype", {"float32"});
    m.one_of("axes", {"dynamic_batch_and_sequence"});
    m.one_of("padding", {"longest"});
    m.count("pad_id", 0);
    m.count("pad_type_id", 0);
    m.filled("pad_token");
    m.one_of("padding_direction", {"left", "right"});
    m.one_of("execution_mode", {"sequential"});
    m.one_of("graph_optimization", {"disabled", "basic", "extended", "all"});
    m.flag("enable_cpu_mem_arena");
    m.flag("enable_mem_pattern");
    m.count("log_severity", native ? 4 : 0, 4);
    m.count("max_graph_depth");
    m.count("max_graph_messages");
    m.finish();
    return m.out();
}

const json::Value& field(const json::Value& record, const char* key) {
    const auto* value = record.find(key);
    if (!value) throw CorpusError(std::string("the relevance scores have no ") + key);
    return *value;
}

}  // namespace

RerankPolicy read_rerank_policy(const json::Value& raw, const std::string& where) {
    Fields m(raw, where);
    RerankPolicy p;
    const auto schema = m.one_of("schema", {"ghimera.offline-reranking/1", "ghimera.offline-reranking/2", "ghimera.offline-reranking/3"});
    const bool native = schema == "ghimera.offline-reranking/3";
    const bool legacy_onnx = schema == "ghimera.offline-reranking/2";
    p.runtime = native ? m.one_of("runtime", {kNativeRank, kJsonRank, kWeightsRank})
                       : m.one_of("runtime", {legacy_onnx ? kOnnx : kTransformers});
    const bool onnx = native ? p.runtime != kWeightsRank : legacy_onnx;
    p.model_id = m.filled("model_id");
    p.revision = m.filled("revision");
    m.one_of("score_semantics", {"single_relevance_logit"});
    m.one_of("input_recipe", {"query_document_pair/1"});
    m.one_of("device", {"cpu"});
    p.model_directory = m.absolute_path("model_directory");
    auto listed = json::Value::array();
    std::map<std::string, std::string> roles;
    const auto& rows = m.need("artifacts");
    if (!rows.is_array()) refuse(where + ".artifacts", "is a list of tables");
    for (const auto& row : rows.as_array()) {
        Fields a(row, where + ".artifacts");
        RerankPolicy::Artifact one{a.text("path"), a.digest("sha256")};
        if (!artifact_path(one.path)) refuse(a.where() + ".path", "is a data file under model_directory (.json, .txt, .model, .safetensors or .onnx)");
        if (!roles.emplace(one.path, a.one_of("role", {"model", "tokenizer"})).second) refuse(a.where() + ".path", one.path + " repeats");
        a.finish();
        listed.push(a.out());
        p.artifacts.push_back(std::move(one));
    }
    m.put("artifacts", std::move(listed));
    const auto held = [&](const std::string& role) { return std::any_of(roles.begin(), roles.end(), [&](const auto& r) { return r.second == role; }); };
    if (!held("model") || !held("tokenizer")) refuse(where + ".artifacts", "lists the files of a model and of its tokenizer");
    p.max_artifact_bytes = m.count("max_artifact_bytes");
    if (native) {
        m.absolute_path("bubblewrap");
        m.count("max_memory_mb", 128, 65536);
    } else m.absolute_path("worker_python");
    const auto work = m.absolute_path("work_directory");
    if (starts_with(work + "/", p.model_directory + "/") || starts_with(p.model_directory + "/", work + "/"))
        refuse(where + ".work_directory", "and model_directory lie apart");
    if (!onnx && !native) {
        m.filled("torch_version");
        m.filled("transformers_version");
    }
    if (native) {
        m.count("cpu_threads", 1, 256);
        m.count("interop_threads", 1, 1);
    } else {
        for (const auto* key : {"cpu_threads", "interop_threads"}) m.count(key);
    }
    p.batch_size = m.count("batch_size");
    m.count("max_workers", 1, native ? 1 : 1LL << 62);
    p.max_pairs = m.count("max_pairs");
    p.max_pair_tokens = m.count("max_pair_tokens");
    p.max_input_chars = m.count("max_input_chars");
    p.max_request_bytes = m.count("max_request_bytes");
    p.max_response_bytes = m.count("max_response_bytes");
    if (native) {
        if (p.max_pair_tokens > 65536 || p.max_pairs > 65536 || p.batch_size > 1024 ||
            p.max_request_bytes > (32 << 20) || p.max_response_bytes > (32 << 20))
            refuse(where, "native limits are at most 65536 tokens, 65536 pairs, 1024 per batch and 32 MiB per message");
    } else m.count("max_diagnostic_bytes");
    p.timeout_seconds = m.above_zero("timeout_seconds");
    if (!native) m.above_zero("cleanup_timeout_seconds");
    else if (p.timeout_seconds > 86400) refuse(where + ".timeout_seconds", "is at most 86400");
    p.max_passages_per_document = m.count("max_passages_per_document");
    p.max_source_documents = m.count("max_source_documents");
    if (std::max({p.batch_size, p.max_passages_per_document, p.max_source_documents}) > p.max_pairs)
        refuse(where + ".max_pairs", "is at least batch_size, max_passages_per_document and max_source_documents");
    if (onnx) {
        std::string model, tokenizer;
        m.put("onnx", read_onnx(m.need("onnx"), where + ".onnx", model, tokenizer, native, p.runtime == kNativeRank));
        if (roles != std::map<std::string, std::string>{{model, "model"}, {tokenizer, "tokenizer"}})
            refuse(where + ".artifacts", "lists onnx.model_file and onnx.tokenizer_file and nothing else");
    } else {
        const auto ends = [&](const char* suffix) { return std::any_of(roles.begin(), roles.end(), [&](const auto& r) { return ends_with(r.first, suffix); }); };
        if (!roles.count("config.json") || !ends(".safetensors") || ends(".onnx"))
            refuse(where + ".artifacts", "holds config.json and .safetensors files, and no .onnx file");
        if (native) {
            Fields w(m.need("safetensors"), where + ".safetensors");
            w.one_of("tokenizers_version", {"0.23.2"});
            const auto file = w.text("tokenizer_file");
            w.count("pad_id", 0, 2147483647);
            w.filled("pad_token");
            w.finish();
            if (!ends_with(file, ".json") || roles[file] != "tokenizer" || roles["config.json"] != "model")
                refuse(where + ".artifacts", "pin config.json and the JSON tokenizer in their respective roles");
            for (const auto& [path, role] : roles)
                if (ends_with(path, ".safetensors") && role != "model")
                    refuse(where + ".artifacts", "weights must have the model role");
            m.put("safetensors", w.out());
        }
    }
    m.finish();
    p.record = m.out();
    return p;
}

std::string artifact_problem(const RerankPolicy& policy) {
    namespace fs = std::filesystem;
    std::error_code error;
    const fs::path root = policy.model_directory;
    if (!fs::is_directory(root, error) || fs::canonical(root, error) != root) return "model_directory is not a directory under its own name";
    std::map<std::string, std::string> declared;
    std::set<std::string> parents;
    for (const auto& one : policy.artifacts) {
        declared[one.path] = one.sha256;
        for (auto up = fs::path(one.path).parent_path(); !up.empty(); up = up.parent_path()) parents.insert(up.string());
    }
    long long bytes = 0;
    for (fs::recursive_directory_iterator at(root, error), end; !error && at != end; at.increment(error)) {
        const auto name = at->path().lexically_relative(root).string();
        const auto kind = at->symlink_status().type();
        if (kind == fs::file_type::directory ? !parents.count(name) : kind != fs::file_type::regular || !declared.count(name))
            return name + " is not among the declared model files";
        if (kind != fs::file_type::regular) continue;
        const auto size = at->file_size();
        if (size > static_cast<uintmax_t>(policy.max_artifact_bytes - bytes)) return "the model files are over max_artifact_bytes";
        bytes += static_cast<long long>(size);
    }
    if (error) return "model_directory cannot be read";
    for (const auto& [name, sha256] : declared) {
        const auto path = (root / name).string();
        File file(std::fopen(path.c_str(), "rb"), &std::fclose);
        if (!file) return name + " is missing";
        if (sha256_file(file.get(), fs::file_size(path)) != sha256) return name + " has changed: its digest is not the declared one";
    }
    return {};
}

RerankRequest rerank_request(const RerankPolicy& policy, const std::string& corpus_id, const std::string& config_sha256,
                             long long generation, const std::string& query, std::vector<RerankCandidate> candidates) {
    RerankRequest r{policy, query, std::move(candidates), {}, {}, 0};
    auto rows = json::Value::array();
    const auto asked = static_cast<long long>(py_len(query));
    for (const auto& c : r.candidates) {
        r.input_chars += asked + static_cast<long long>(py_len(c.text));
        rows.push(object({{"passage_id", c.passage}, {"document_id", c.document_id}, {"passage_sha256", c.passage_sha256}, {"text", c.text},
                          {"text_sha256", sha256_hex(c.text)}, {"cosine", c.cosine}, {"language", c.language}}));
    }
    r.record = object({{"schema", "ghimera.rerank-request/1"}, {"policy", policy.record}, {"corpus_id", corpus_id},
                       {"config_sha256", config_sha256}, {"generation", generation}, {"query", query}, {"candidates", std::move(rows)}});
    const auto bytes = record_json(r.record);
    if (static_cast<long long>(r.candidates.size()) > policy.max_pairs) throw CorpusError("more passages to re-rank than reranking.max_pairs");
    if (asked > policy.max_input_chars || r.input_chars > policy.max_input_chars) throw CorpusError("more text to re-rank than reranking.max_input_chars");
    if (static_cast<long long>(bytes.size()) > policy.max_request_bytes) throw CorpusError("the re-ranking request is over reranking.max_request_bytes");
    r.sha256 = sha256_hex(bytes);
    return r;
}

void check_scores(const json::Value& scores, const RerankRequest& request) {
    const auto wrong = [] { throw CorpusError("the relevance scores do not answer every passage once, whole and in finite numbers"); };
    if (!scores.is_object() || scores.size() != 3 || scores.str("schema") != "ghimera.rerank-scores/1" || scores.str("request_sha256") != request.sha256) wrong();
    const auto& rows = field(scores, "scores");
    std::set<long long> answered, asked;
    for (const auto& c : request.candidates) asked.insert(c.passage);
    if (!rows.is_array() || rows.size() != asked.size()) wrong();
    for (const auto& row : rows.as_array()) {
        const auto& logit = field(row, "logit");
        const auto& tokens = field(row, "pair_tokens");
        if (row.size() != 3 || !logit.is_number() || !std::isfinite(logit.as_number()) || !tokens.is_int() || tokens.as_int() < 1 ||
            tokens.as_int() > request.policy.max_pair_tokens) wrong();
        answered.insert(field(row, "passage_id").as_int());
    }
    if (answered != asked) wrong();
    if (static_cast<long long>(record_json(scores).size()) > request.policy.max_response_bytes) throw CorpusError("the relevance scores are over reranking.max_response_bytes");
}

RerankChoice choose_reranked(const RerankRequest& request, const json::Value& scores, long long top_k, double minimum_cosine,
                             const std::vector<std::string>& languages) {
    check_scores(scores, request);
    std::map<long long, const RerankCandidate*> candidates;
    for (const auto& c : request.candidates) candidates[c.passage] = &c;
    std::vector<std::pair<double, long long>> order;
    for (const auto& row : field(scores, "scores").as_array()) order.emplace_back(-row.find("logit")->as_number(), row.find("passage_id")->as_int());
    std::sort(order.begin(), order.end());
    std::map<std::string, long long> documents;
    RerankChoice out;
    auto decisions = json::Value::array();
    for (const auto& [_, id] : order) {
        const auto& c = *candidates.at(id);
        const auto kept = documents.find(c.document_id);
        const char* reason = "selected";
        if (c.cosine < minimum_cosine) reason = "minimum_cosine";
        else if (!languages.empty() && !std::count(languages.begin(), languages.end(), c.language)) reason = "language";
        else if (kept != documents.end() && kept->second >= request.policy.max_passages_per_document) reason = "passages_per_document";
        else if (kept == documents.end() && static_cast<long long>(documents.size()) >= request.policy.max_source_documents) reason = "document_limit";
        else if (static_cast<long long>(out.selected.size()) >= top_k) reason = "top_k";
        else {
            ++documents[c.document_id];
            out.selected.push_back(id);
        }
        decisions.push(object({{"passage_id", id}, {"reason", reason}}));
    }
    auto wanted = json::Value::array();
    for (const auto& one : languages) wanted.push(one);
    out.record = object({{"schema", "ghimera.reranking-evidence/1"}, {"request", request.record}, {"scores", scores}, {"top_k", top_k},
                         {"minimum_cosine", minimum_cosine}, {"languages", std::move(wanted)}, {"decisions", std::move(decisions)}});
    return out;
}

json::Value score_pairs(const RerankRequest& request, PairModel& model) {
    std::vector<std::string> texts;
    for (const auto& c : request.candidates) texts.push_back(c.text);
    const auto lengths = texts.empty() ? std::vector<long long>{} : model.token_lengths(request.query, texts);
    if (lengths.size() != texts.size() ||
        std::any_of(lengths.begin(), lengths.end(), [&](long long n) { return n < 1 || n > request.policy.max_pair_tokens; }))
        throw CorpusError("a question and passage together are over reranking.max_pair_tokens, and texts are not cut to fit");
    auto rows = json::Value::array();
    const auto step = static_cast<size_t>(request.policy.batch_size);
    for (size_t from = 0; from < texts.size(); from += step) {
        const std::vector<std::string> batch(texts.begin() + static_cast<long>(from), texts.begin() + static_cast<long>(std::min(texts.size(), from + step)));
        const auto logits = model.predict(request.query, batch);
        if (logits.size() != batch.size()) throw CorpusError("the relevance model answered only part of a batch");
        for (size_t i = 0; i < batch.size(); ++i)
            rows.push(object({{"passage_id", request.candidates[from + i].passage}, {"logit", logits[i]}, {"pair_tokens", lengths[from + i]}}));
    }
    auto scores = object({{"schema", "ghimera.rerank-scores/1"}, {"request_sha256", request.sha256}, {"scores", std::move(rows)}});
    check_scores(scores, request);
    return scores;
}

std::unique_ptr<PassageReranker> make_reranker(const RerankPolicy& policy) {
    if (policy.runtime == kNativeRank || policy.runtime == kJsonRank || policy.runtime == kWeightsRank) return local_reranker(policy);
    throw CorpusError(policy.runtime == kOnnx
        ? "reranking.runtime onnx_sequence_classification/1 needs ONNX Runtime and its exact Python tokenizer integration. Native exports require explicit approval under schema /3"
        : "reranking.runtime transformers_sequence_classification/1 needs PyTorch and Transformers. "
          "Compatible safetensors require explicit approval under schema /3");
}

}  // namespace ghn::corpus
