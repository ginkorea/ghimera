#include "record_json.hpp"

#include <cmath>

namespace ghn::ai {

namespace {

// Python's repr, except that pydantic writes 0.00001 in full and never pads a negative exponent.
std::string record_float(double d) {
    auto text = json::python_float(d);
    const auto e = text.find("e-0");
    if (e == std::string::npos) return text;
    if (text[e + 3] != '5') return text.substr(0, e + 2) + text.substr(e + 3);
    const bool negative = text[0] == '-';
    auto digits = text.substr(negative, e - negative);
    std::erase(digits, '.');
    return (negative ? "-0.0000" : "0.0000") + digits;
}

void write(std::string& out, const json::Value& value) {
    using Kind = json::Value::Kind;
    if (value.kind() == Kind::Float) {
        out += record_float(value.as_number());
    } else if (value.kind() == Kind::Array) {
        out += '[';
        for (size_t i = 0; i < value.size(); ++i) {
            if (i) out += ',';
            write(out, value.as_array()[i]);
        }
        out += ']';
    } else if (value.kind() == Kind::Object) {
        out += '{';
        bool first = true;
        for (const auto& [name, member] : value.members()) {
            if (!first) out += ',';
            first = false;
            out += json::quote(name) + ":";
            write(out, member);
        }
        out += '}';
    } else {
        out += json::dump(value);
    }
}

}  // namespace

std::string record_json(const json::Value& value) {
    std::string out;
    write(out, value);
    return out;
}

json::Value without_nulls(const json::Value& value) {
    if (value.is_array()) {
        auto out = json::Value::array();
        for (const auto& item : value.as_array()) out.push(without_nulls(item));
        return out;
    }
    if (!value.is_object()) return value;
    auto out = json::Value::object();
    for (const auto& [name, member] : value.members())
        if (!member.is_null()) out.members().emplace_back(name, without_nulls(member));
    return out;
}

}  // namespace ghn::ai
