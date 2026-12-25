// The bytes the Python core's records are hashed as. Two forms exist there and both are needed:
// record_json is pydantic's own writer, sorted_json its "content digest" form.
#pragma once
#include <string>

#include "json.hpp"
#include "util.hpp"

namespace ghn::ai {

std::string record_json(const json::Value& value);
inline std::string record_digest(const json::Value& value) { return sha256_hex(record_json(value)); }

inline std::string sorted_json(const json::Value& value) { return json::dump(value, {.sort_keys = true}); }
inline std::string content_digest_of(const json::Value& value) { return sha256_hex(sorted_json(value)); }

// The same value without members that are null, at any depth (pydantic's exclude_none).
json::Value without_nulls(const json::Value& value);

// {"a": 1, "b": 2} in the order written.
inline json::Value fields(std::initializer_list<json::Member> members) {
    auto out = json::Value::object();
    for (const auto& [name, value] : members) out.members().emplace_back(name, value);
    return out;
}
inline std::vector<std::string> texts_of(const json::Value& list) {
    std::vector<std::string> out;
    for (const auto& one : list.as_array()) out.push_back(one.as_string());
    return out;
}
inline json::Value strings(const std::vector<std::string>& values) {
    auto out = json::Value::array();
    for (const auto& value : values) out.push(value);
    return out;
}

}  // namespace ghn::ai
