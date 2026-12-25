// The records of the research graph and of the AI jobs on it, as Ghimera's Python core writes them: one table
// of shapes holds every record's fields, limits and order, so what either side writes the other can read.
#pragma once
#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include "ai.hpp"
#include "json.hpp"

namespace ghn::graph {

using json::Array;
using json::Value;

// A step that stops, with one of the refusal reasons: graph_contract, graph_sink_failed, research_contract,
// semantic_extraction_failed, bound_exceeded, adapter_contract, model_unavailable.
struct Refused : AiError {
    using AiError::AiError;
};

// The record with its defaults filled in and its fields in their declared order. An unknown field, a wrong
// type, a broken limit or a record that contradicts itself is a SpecError that names the place.
Value record(const std::string& type, const Value& raw, const std::string& where = "");

std::string canonical(const Value& value);  // sorted keys: what digests and saved files are made of
std::string digest(const Value& value);     // sha256 of the canonical form
std::string wire(const Value& value);       // declared order, as records are sent and measured
std::string wire_digest(const Value& value);
Value sealed(const std::string& type, const std::string& prefix, Value fields);  // id = prefix:digest
std::string base64(const std::string& bytes);
std::string base64_decode(const std::string& text);
bool sealed_right(const std::string& prefix, const Value& value);

// Fields that may be absent read as null, empty or zero.
const Value& at(const Value& value, std::string_view key);
bool has(const Value& value, std::string_view key);
const std::string& str(const Value& value, std::string_view key);
long long num(const Value& value, std::string_view key);
const Array& list(const Value& value, std::string_view key);
std::vector<std::string> strings(const Value& value, std::string_view key);
const Value& at(const Value&& gone, std::string_view key) = delete;  // the field would outlive its record
const std::string& str(const Value&& gone, std::string_view key) = delete;
const Array& list(const Value&& gone, std::string_view key) = delete;
Value object(std::initializer_list<json::Member> members);
Value with(Value value, const std::string& key, Value field);
bool contains(const std::vector<std::string>& values, const std::string& value);
bool subset(const std::vector<std::string>& part, const std::vector<std::string>& whole);
template <class T>
bool distinct(std::vector<T> values) {
    std::sort(values.begin(), values.end());
    return std::adjacent_find(values.begin(), values.end()) == values.end();
}

// What a document node is called: its address, its bytes, its reading, and how each was come by.
std::string document_identity(const Value& node);
// A stretch of a document's text, or one of its picture readings, as evidence tied to the exact characters.
Value text_evidence(const std::string& document_id, const std::string& document_sha256, const std::string& text,
                    size_t start, size_t end, const Value& pdf_reading = {});
Value picture_evidence(const std::string& document_id, const Value& reading, size_t span);
bool evidence_matches(const Value& evidence, const Value& document_node);

}  // namespace ghn::graph
