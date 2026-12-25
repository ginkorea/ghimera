#include "page_inference.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "util.hpp"

#ifdef GHN_ONNX
#include <onnxruntime_cxx_api.h>
#include "onnx_guard.hpp"
#endif

namespace ghn::docs {

#ifndef GHN_ONNX
std::string inference_version() { return {}; }
std::unique_ptr<ModelRunner> page_runner(const json::Value&, int) {
    throw DocumentError("page_models needs an ONNX Runtime build");
}
#else
namespace {

constexpr size_t max_elements = 64u << 20;
constexpr float exact = 16777216;

template <typename Shape>
size_t count(const Shape& shape) {
    if (shape.size() > 8) throw DocumentError("too many page tensor dimensions");
    size_t total = 1;
    for (auto side : shape) {
        if (side < 1 || static_cast<size_t>(side) > max_elements / total)
            throw DocumentError("empty or oversized page tensor");
        total *= static_cast<size_t>(side);
    }
    return total;
}

Tensor unpack(const Ort::Value& value) {
    if (!value.IsTensor()) throw DocumentError("expected a page tensor");
    const auto info = value.GetTensorTypeAndShapeInfo();
    const auto shape = info.GetShape();
    const auto n = count(shape);
    Tensor out;
    out.shape.assign(shape.begin(), shape.end());
    out.values.reserve(n);
    switch (info.GetElementType()) {
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT: {
            const auto* data = value.GetTensorData<float>();
            for (size_t i = 0; i < n; ++i) {
                if (!std::isfinite(data[i])) throw DocumentError("nonfinite page model output");
                out.values.push_back(data[i]);
            }
            break;
        }
        case ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64: {
            const auto* data = value.GetTensorData<int64_t>();
            for (size_t i = 0; i < n; ++i) {
                if (data[i] < -16777216 || data[i] > 16777216) throw DocumentError("page index outside exact range");
                out.values.push_back(static_cast<float>(data[i]));
            }
            break;
        }
        default: throw DocumentError("unsupported page model output type");
    }
    return out;
}

class CpuRunner final : public ModelRunner {
    Ort::Env env_{ORT_LOGGING_LEVEL_FATAL, "ghimera-documents"};
    Ort::SessionOptions options_;
    std::map<std::string, Ort::Session> sessions_;
    std::map<std::string, std::pair<std::string, long long>> pins_;
    std::map<std::string, std::string> metadata_;

    std::string verified(const std::string& file) const {
        const auto it = pins_.find(file);
        if (it == pins_.end()) throw DocumentError("unapproved page model file");
        auto data = read_file(file);
        if (static_cast<long long>(data.size()) != it->second.second || sha256_hex(data) != it->second.first)
            throw DocumentError("page model file changed since approval");
        return data;
    }

    Ort::Session& session(const std::string& file) {
        const auto it = sessions_.find(file);
        if (it != sessions_.end()) return it->second;
        const auto data = verified(file);
        try {
            require_standalone_model(data, 64, 2000000);
        } catch (const std::invalid_argument& e) {
            throw DocumentError(e.what());
        }
        // Load these exact bytes. No model path, external weights directory or custom op library.
        return sessions_.try_emplace(file, env_, data.data(), data.size(), options_).first->second;
    }

public:
    CpuRunner(const json::Value& pins, int threads) {
        if (threads < 1 || threads > 256) throw DocumentError("invalid inference thread limit");
        for (const auto& pin : pins.as_array())
            pins_.emplace(pin.str("path"), std::make_pair(pin.str("sha256"), pin.integer("size_bytes")));
        options_.SetExecutionMode(ORT_SEQUENTIAL).SetIntraOpNumThreads(threads).SetInterOpNumThreads(1);
        options_.DisableCpuMemArena().DisableMemPattern();
    }

    std::string metadata(const std::string& file) override {
        if (!metadata_.contains(file)) metadata_[file] = verified(file);
        return metadata_.at(file);
    }

    std::vector<Tensor> run(const std::string& file, const std::vector<Tensor>& inputs) override try {
        auto& model = session(file);
        const size_t n = model.GetInputCount(), m = model.GetOutputCount();
        if (n != inputs.size() || !m || m > 8) throw DocumentError("unexpected page model input or output count");
        Ort::AllocatorWithDefaultOptions allocator;
        std::vector<Ort::AllocatedStringPtr> names;
        std::vector<const char*> in, out;
        std::vector<Ort::Value> args;
        for (size_t i = 0; i < n; ++i) {
            in.push_back(names.emplace_back(model.GetInputNameAllocated(i, allocator)).get());
            const auto& input = inputs[i];
            if (count(input.shape) != input.values.size()) throw DocumentError("invalid page model input shape");
            std::vector<int64_t> shape(input.shape.begin(), input.shape.end());
            auto type = model.GetInputTypeInfo(i);
            const auto kind = type.GetTensorTypeAndShapeInfo().GetElementType();
            if (kind != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT && kind != ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64)
                throw DocumentError("unsupported page model input type");
            auto& arg = args.emplace_back(Ort::Value::CreateTensor(allocator, shape.data(), shape.size(), kind));
            if (kind == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                std::copy(input.values.begin(), input.values.end(), arg.GetTensorMutableData<float>());
            } else {
                auto* dest = arg.GetTensorMutableData<int64_t>();
                for (float v : input.values) {
                    if (!std::isfinite(v) || std::abs(v) > exact || v != std::trunc(v))
                        throw DocumentError("invalid page model index");
                    *dest++ = static_cast<int64_t>(v);
                }
            }
        }
        for (size_t i = 0; i < m; ++i) out.push_back(names.emplace_back(model.GetOutputNameAllocated(i, allocator)).get());
        const auto results = model.Run(Ort::RunOptions{nullptr}, in.data(), args.data(), n, out.data(), m);
        std::vector<Tensor> tensors;
        for (const auto& result : results) tensors.push_back(unpack(result));
        return tensors;
    } catch (const Ort::Exception&) {
        throw DocumentError("ONNX Runtime could not execute a page model, check the export and tensor contract");
    }
};
}  // namespace

std::string inference_version() { return OrtGetApiBase()->GetVersionString(); }
std::unique_ptr<ModelRunner> page_runner(const json::Value& pins, int threads) {
    return std::make_unique<CpuRunner>(pins, threads);
}
#endif
}  // namespace ghn::docs
