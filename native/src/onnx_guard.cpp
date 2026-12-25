#include "onnx_guard.hpp"

#include <onnx/onnx-ml.pb.h>

#include <stdexcept>
#include <vector>

namespace ghn {
namespace {
using google::protobuf::FieldDescriptor;
using google::protobuf::Message;

void inspect(const Message& message, long long depth, long long& remaining) {
    if (depth < 0 || --remaining < 0) throw std::invalid_argument("ONNX graph exceeds inspection bounds");
    const auto* fields = message.GetReflection();
    if (!fields->GetUnknownFields(message).empty()) throw std::invalid_argument("unsupported ONNX graph fields");
    if (message.GetDescriptor() == onnx::TensorProto::descriptor()) {
        const auto& tensor = static_cast<const onnx::TensorProto&>(message);
        if (tensor.external_data_size() || tensor.data_location() != onnx::TensorProto::DEFAULT)
            throw std::invalid_argument("external ONNX tensor data is forbidden");
    }
    std::vector<const FieldDescriptor*> present;
    fields->ListFields(message, &present);
    for (auto* field : present) {
        if (field->cpp_type() != FieldDescriptor::CPPTYPE_MESSAGE) continue;
        if (field->is_repeated()) {
            const int n = fields->FieldSize(message, field);
            if (n > remaining) throw std::invalid_argument("ONNX graph exceeds inspection bounds");
            for (int i = 0; i < n; ++i) inspect(fields->GetRepeatedMessage(message, field, i), depth - 1, remaining);
        } else {
            inspect(fields->GetMessage(message, field), depth - 1, remaining);
        }
    }
}
}  // namespace

void require_standalone_model(const std::string& bytes, long long depth, long long messages) {
    onnx::ModelProto model;
    if (!model.ParseFromString(bytes) || !model.has_graph()) throw std::invalid_argument("invalid ONNX model");
    inspect(model, depth, messages);
}
}  // namespace ghn
