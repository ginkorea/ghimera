#include "safetensors.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <numeric>
#include <set>

#include "local_rerank.hpp"
#include "util.hpp"

namespace ghn::corpus {
namespace {
using V = std::vector<float>;
using json::Value;

void require(bool valid, const char* message = "invalid safetensors weights") {
    if (!valid) throw CorpusError(message);
}

void unique_keys(const Value& row) {
    std::set<std::string> keys;
    for (const auto& [name, _] : row.members()) require(keys.insert(name).second);
}

const Value& field(const Value& row, const char* name) {
    const auto* value = row.find(name);
    require(value != nullptr, "missing model parameter");
    return *value;
}

size_t dimension(const Value& v) {
    const auto n = v.as_int();
    require(n > 0 && n <= (1 << 24), "invalid model dimension");
    return static_cast<size_t>(n);
}

// PyTorch tensors are row-major. Decode only floating point data, never a
// serialized graph or a filename supplied by checkpoint metadata.
struct Tensor {
    std::vector<size_t> shape;
    V data;
};

struct Weights {
    std::map<std::string, Tensor> tensors;

    void add(const std::string& file) {
        static_assert(std::endian::native == std::endian::little);
        require(file.size() > 8 && file[8] == '{');
        uint64_t length;
        std::memcpy(&length, file.data(), 8);
        require(length <= file.size() - 8 && length <= 8 * 1024 * 1024);
        const auto header = json::parse(file.substr(8, length));
        unique_keys(header);
        const size_t size = file.size() - 8 - length;
        std::map<size_t, size_t> spans;
        for (const auto& [name, desc] : header.members()) {
            unique_keys(desc);
            if (name == "__metadata__") {
                for (const auto& [key, val] : desc.members())
                    require(val.is_string() && (key != "format" || val.as_string() == "pt"));
                continue;
            }
            const auto dtype = desc.str("dtype");
            require(dtype == "F32" || dtype == "F16" || dtype == "BF16", "unsupported weight dtype");
            const size_t width = dtype == "F32" ? 4 : 2;
            const auto& offsets = field(desc, "data_offsets").as_array();
            require(offsets.size() == 2 && offsets[0].as_int() >= 0 && offsets[1].as_int() > offsets[0].as_int());
            const size_t start = offsets[0].as_int(), end = offsets[1].as_int();
            require(end <= size && spans.emplace(start, end).second);
            const auto [it, fresh] = tensors.try_emplace(name);
            require(fresh);
            auto& t = it->second;
            size_t bytes = width;
            for (const auto& d : field(desc, "shape").as_array()) {
                const auto n = dimension(d);
                require(t.shape.size() < 2 && n <= (end - start) / bytes);
                bytes *= n;
                t.shape.push_back(n);
            }
            require(!t.shape.empty() && bytes == end - start);
            const char* src = file.data() + 8 + length + start;
            t.data.resize(bytes / width);
            if (width == 4) std::memcpy(t.data.data(), src, bytes);
            else for (auto& value : t.data) {
                uint16_t bits;
                std::memcpy(&bits, src, 2);
                src += 2;
                if (dtype == "BF16") value = std::bit_cast<float>(uint32_t(bits) << 16);
                else {
                    const auto exp = (bits >> 10) & 31;
                    require(exp != 31);
                    const auto mantissa = (bits & 1023) + (exp ? 1024 : 0);
                    value = std::ldexp(float(bits & 32768 ? -mantissa : mantissa), exp ? exp - 25 : -24);
                }
            }
            for (float value : t.data) require(std::isfinite(value));
        }
        size_t cursor = 0;
        for (const auto& [start, end] : spans) {
            require(start == cursor);
            cursor = end;
        }
        require(cursor == size && size > 0);
    }

    V take(const std::string& name, std::vector<size_t> shape) {
        auto node = tensors.extract(name);
        require(!node.empty() && node.mapped().shape == shape, "missing or incompatible classifier tensor");
        return std::move(node.mapped().data);
    }
};

float dot(const float* a, const float* b, size_t n) {
    return std::transform_reduce(a, a + n, b, 0.0f);
}

struct Linear {
    size_t in, out;
    V weight, bias;
    Linear(Weights& w, const std::string& name, size_t i, size_t o)
        : in(i), out(o), weight(w.take(name + ".weight", {o,i})), bias(w.take(name + ".bias", {o})) {}

    V operator()(const V& x) const {
        V y(x.size() / in * out);
        for (size_t row = 0; row < x.size() / in; ++row)
            for (size_t j = 0; j < out; ++j)
                y[row*out+j] = bias[j] + dot(x.data() + row*in, weight.data() + j*in, in);
        return y;
    }
};

struct Norm {
    V weight, bias;
    Norm(Weights& w, const std::string& name, size_t h)
        : weight(w.take(name + ".weight", {h})), bias(w.take(name + ".bias", {h})) {}

    void apply(V& x, double eps, const V* residual = nullptr) const {
        if (residual) for (size_t i = 0; i < x.size(); ++i) x[i] += (*residual)[i];
        const size_t h = weight.size();
        for (size_t i = 0; i < x.size(); i += h) {
            const double mean = std::accumulate(x.data()+i, x.data()+i+h, 0.) / double(h);
            double sum = 0;
            for (size_t j = 0; j < h; ++j) {
                const double d = x[i+j] - mean;
                sum += d*d;
            }
            const double scale = 1. / std::sqrt(sum / double(h) + eps);
            for (size_t j = 0; j < h; ++j)
                x[i+j] = float((x[i+j] - mean) * scale * weight[j] + bias[j]);
        }
    }
};

struct Layer {
    Linear q, k, v, attention, hidden, output;
    Norm after_attention, after_output;

    Layer(Weights& w, const std::string& p, size_t h, size_t f)
        : q(w,p+"attention.self.query",h,h), k(w,p+"attention.self.key",h,h),
          v(w,p+"attention.self.value",h,h), attention(w,p+"attention.output.dense",h,h),
          hidden(w,p+"intermediate.dense",h,f), output(w,p+"output.dense",f,h),
          after_attention(w,p+"attention.output.LayerNorm",h), after_output(w,p+"output.LayerNorm",h) {}

    // One softmax row at a time keeps scratch linear in sequence length.
    V attend(const V& x, size_t heads) const {
        const auto queries = q(x), keys = k(x), values = v(x);
        const auto h = q.in, n = x.size() / h, d = h / heads;
        const float scale = 1 / std::sqrt(float(d));
        V result(x.size()), logits(n);
        for (size_t i = 0; i < x.size(); i += d) {
            const auto offset = i % h;
            for (size_t j = 0; j < n; ++j)
                logits[j] = dot(queries.data()+i, keys.data()+j*h+offset, d) * scale;
            const auto peak = *std::max_element(logits.begin(), logits.end());
            float total = 0;
            for (auto& a : logits) total += (a = std::exp(a-peak));
            for (size_t j = 0; j < n; ++j) {
                const float a = logits[j] / total;
                for (size_t t = 0; t < d; ++t) result[i+t] += a * values[j*h+offset+t];
            }
        }
        return attention(result);
    }
};

class Encoder final : public Classifier {
    bool roberta;
    size_t h, heads, pad, positions, vocab, segments;
    double eps;
    std::string activation;
    V words, pos, types;
    Norm norm;
    Linear pool, classifier;
    std::vector<Layer> layers;
public:
    Encoder(Weights& w, const Value& c, const std::string& prefix, size_t padding)
        : roberta(prefix == "roberta."), h(dimension(field(c,"hidden_size"))),
          heads(dimension(field(c,"num_attention_heads"))), pad(padding),
          positions(dimension(field(c,"max_position_embeddings"))), vocab(dimension(field(c,"vocab_size"))),
          segments(dimension(field(c,"type_vocab_size"))),
          eps(c.has("layer_norm_eps") ? field(c,"layer_norm_eps").as_number() : 1e-12),
          activation(c.str("hidden_act","gelu")),
          words(w.take(prefix+"embeddings.word_embeddings.weight",{vocab,h})),
          pos(w.take(prefix+"embeddings.position_embeddings.weight",{positions,h})),
          types(w.take(prefix+"embeddings.token_type_embeddings.weight",{segments,h})),
          norm(w,prefix+"embeddings.LayerNorm",h),
          pool(w,roberta ? "classifier.dense" : "bert.pooler.dense",h,h),
          classifier(w,roberta ? "classifier.out_proj" : "classifier",h,1) {
        require(h % heads == 0 && pad < vocab && eps > 0 && std::isfinite(eps), "invalid encoder parameters");
        require(activation == "gelu" || activation == "relu" || activation == "silu", "unsupported activation");
        const auto n = dimension(field(c,"num_hidden_layers")), f = dimension(field(c,"intermediate_size"));
        for (size_t i = 0; i < n; ++i)
            layers.emplace_back(w, prefix + "encoder.layer." + std::to_string(i) + ".", h, f);
        require(w.tensors.empty(), "unexpected model weights");
    }

    void validate(uint32_t max_id, const std::vector<int64_t>& type_ids) const override {
        require(max_id < vocab, "tokenizer vocabulary exceeds model embeddings");
        for (const auto type : type_ids)
            require(size_t(type) < segments, "tokenizer emits unsupported segment ids");
    }

    double logit(const std::vector<int64_t>& ids, const std::vector<int64_t>& type_ids) const override {
        require(!ids.empty() && ids.size() == type_ids.size() && ids.size() <= positions, "invalid pair length");
        V x(ids.size()*h);
        size_t next = pad;
        for (size_t i = 0; i < ids.size(); ++i) {
            const size_t id = ids[i], type = type_ids[i];
            const auto index = roberta ? (id == pad ? pad : ++next) : i;
            require(id < vocab && type < segments && index < positions, "tokenizer outside model dimensions");
            for (size_t j = 0; j < h; ++j)
                x[i*h+j] = words[id*h+j] + types[type*h+j] + pos[index*h+j];
        }
        norm.apply(x,eps);
        for (const auto& layer : layers) {
            auto a = layer.attend(x,heads);
            layer.after_attention.apply(a,eps,&x);
            auto b = layer.hidden(a);
            for (auto& z : b) {
                if (activation == "gelu") z *= 0.5f * (1 + std::erf(z / std::sqrt(2.f)));
                else if (activation == "relu") z = std::max(z,0.f);
                else z /= 1 + std::exp(-z);
            }
            x = layer.output(b);
            layer.after_output.apply(x,eps,&a);
        }
        x.resize(h);
        auto pooled = pool(x);
        for (auto& z : pooled) z = std::tanh(z);
        const auto score = classifier(pooled).front();
        require(std::isfinite(score), "nonfinite classifier output");
        return score;
    }
};
}  // namespace

std::unique_ptr<Classifier> load_classifier(const RerankPolicy& policy) {
    const auto c = json::parse(ranking_artifact(policy, "config.json"));
    unique_keys(c);
    const auto type = c.str("model_type");
    const std::map<std::string,std::string> names{{"bert","BertForSequenceClassification"},
        {"roberta","RobertaForSequenceClassification"}, {"xlm-roberta","XLMRobertaForSequenceClassification"}};
    require(names.contains(type), "unsupported safetensors model type");
    if (const auto* arch = c.find("architectures"))
        require(arch->size() == 1 && arch->as_array()[0].as_string() == names.at(type), "wrong model architecture");
    const auto pad = field(policy.record,"safetensors").integer("pad_id");
    require(!c.has("auto_map") && c.integer("num_labels",1) == 1 &&
            (!c.has("id2label") || field(c,"id2label").size() == 1) &&
            c.integer("pad_token_id",pad) == pad && c.str("position_embedding_type","absolute") == "absolute" &&
            (!c.has("is_decoder") || !field(c,"is_decoder").as_bool()) &&
            (!c.has("add_cross_attention") || !field(c,"add_cross_attention").as_bool()),
            "expected a single-logit absolute-position encoder");
    Weights weights;
    for (const auto& file : policy.artifacts)
        if (ends_with(file.path, ".safetensors")) weights.add(ranking_artifact(policy,file.path));
    return std::make_unique<Encoder>(weights,c,type == "bert" ? "bert." : "roberta.",pad);
}
}  // namespace ghn::corpus
