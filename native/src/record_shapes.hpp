// The records a run keeps, in the shapes of the Python version (record_shapes.jsonl is written from its
// models): a record is checked field by field, gets the same defaults, and is written byte for byte as
// Python writes it, so digests agree and either version reads what the other wrote. Rules that tie
// several fields or records together stand with the code that owns those records.
#pragma once
#include <stdexcept>
#include <string>

#include "json.hpp"

namespace ghn::record {

class RecordError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

[[noreturn]] void refuse(const std::string& why);

// `raw` as a whole record: unknown, missing and mistyped fields are refused by name, absent ones get
// their default, and the fields stand in declared order. Fields Python leaves out are left out.
json::Value read(const std::string& shape, const json::Value& raw);
json::Value parse(const std::string& shape, const std::string& text);  // JSON text

std::string canonical(const json::Value& record);  // keys sorted: what the run log's chain is taken over
std::string text(const json::Value& record);       // declared order: pydantic's model_dump_json
std::string digest(const json::Value& record);     // SHA-256 of text()

// A field that holds bytes, as URL-safe base64.
std::string pack(const std::string& bytes);
std::string unpack(const std::string& field);
// The standard alphabet, for the fields that Python encodes itself.
std::string unpack_standard(const std::string& field);

bool same(const json::Value* a, const json::Value* b);  // an absent field equals null
bool given(const json::Value& record, const std::string& key);  // there and not null

}  // namespace ghn::record
