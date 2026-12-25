#include "reply_shape.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "rx.hpp"
#include "util.hpp"

namespace ghn::ai {

namespace {

const Regex& pattern_of(const std::string& text) {
    static std::mutex mu;
    static std::map<std::string, std::unique_ptr<Regex>> known;
    std::lock_guard lock(mu);
    auto& one = known[text];
    // Here $ is the very end, as in the Python core's checker, never a place before a last newline.
    if (!one) one = std::make_unique<Regex>(ends_with(text, "$") ? text.substr(0, text.size() - 1) + "\\Z" : text);
    return *one;
}

bool is_date(const std::string& text) {
    static const Regex form(R"(\A[0-9]{4}-[0-9]{2}-[0-9]{2}\Z)");
    if (!form.search(text)) return false;
    using namespace std::chrono;
    return year_month_day(year(std::stoi(text)), month(static_cast<unsigned>(std::stoi(text.substr(5)))),
                          day(static_cast<unsigned>(std::stoi(text.substr(8))))).ok();
}

struct Checker {
    const json::Value& top;

    const json::Value& resolve(const std::string& ref) const {
        const auto* definitions = top.find("$defs");
        const auto* found = starts_with(ref, "#/$defs/") && definitions ? definitions->find(ref.substr(8)) : nullptr;
        if (!found) throw std::logic_error("unknown schema reference " + ref);
        return *found;
    }

    static bool has_type(const json::Value& v, const std::string& type) {
        if (type == "object") return v.is_object();
        if (type == "array") return v.is_array();
        if (type == "string") return v.is_string();
        if (type == "integer") return v.is_int();
        if (type == "number") return v.is_number();
        if (type == "boolean") return v.is_bool();
        if (type == "null") return v.is_null();
        throw std::logic_error("unknown schema type " + type);
    }

    std::string check(const json::Value& v, const json::Value& schema, const std::string& where) const {
        const auto fault = [&](const std::string& what) { return where + " " + what; };
        for (const auto& [name, rule] : schema.members()) {
            if (name == "$ref") {
                if (auto bad = check(v, resolve(rule.as_string()), where); !bad.empty()) return bad;
            } else if (name == "type") {
                if (!has_type(v, rule.as_string())) return fault("is not of type " + rule.as_string());
            } else if (name == "const") {
                if (!(v == rule)) return fault("has another value than the one allowed");
            } else if (name == "enum") {
                const auto& values = rule.as_array();
                if (std::find(values.begin(), values.end(), v) == values.end()) return fault("is not one of the values allowed");
            } else if (name == "anyOf" || name == "oneOf") {
                std::string first;
                bool fits = false;
                for (const auto& one : rule.as_array()) {
                    const auto bad = check(v, one, where);
                    fits |= bad.empty();
                    if (first.empty()) first = bad;
                }
                if (!fits) return first;
            } else if (name == "pattern") {
                if (v.is_string() && !pattern_of(rule.as_string()).search(v.as_string())) return fault("does not have the form asked for");
            } else if (name == "format") {
                if (rule.as_string() != "date") throw std::logic_error("unknown schema format " + rule.as_string());
                if (v.is_string() && !is_date(v.as_string())) return fault("is not a date");
            } else if (name == "minLength" || name == "maxLength") {
                if (!v.is_string()) continue;
                const auto size = static_cast<int64_t>(py_len(v.as_string()));
                if (name == "minLength" ? size < rule.as_int() : size > rule.as_int()) return fault(name == "minLength" ? "is empty or too short" : "is too long");
            } else if (name == "minItems" || name == "maxItems") {
                if (!v.is_array()) continue;
                const auto size = static_cast<int64_t>(v.size());
                if (name == "minItems" ? size < rule.as_int() : size > rule.as_int()) return fault(name == "minItems" ? "has too few entries" : "has too many entries");
            } else if (name == "minimum" || name == "maximum" || name == "exclusiveMinimum") {
                if (!v.is_number()) continue;
                const double n = v.as_number(), bound = rule.as_number();
                if (name == "minimum" ? n < bound : name == "maximum" ? n > bound : n <= bound) return fault("is outside its bounds");
            } else if (name == "items") {
                if (!v.is_array()) continue;
                for (size_t i = 0; i < v.size(); ++i)
                    if (auto bad = check(v.as_array()[i], rule, where + "[" + std::to_string(i) + "]"); !bad.empty()) return bad;
            } else if (name == "required") {
                if (!v.is_object()) continue;
                for (const auto& key : rule.as_array())
                    if (!v.has(key.as_string())) return where + "." + key.as_string() + " is missing";
            } else if (name == "properties") {
                if (!v.is_object()) continue;
                std::set<std::string> seen;
                for (const auto& [key, member] : v.members()) {
                    if (!seen.insert(key).second) return fault("names a field twice");
                    if (const auto* one = rule.find(key))
                        if (auto bad = check(member, *one, where + "." + key); !bad.empty()) return bad;
                }
            } else if (name == "additionalProperties") {
                if (!rule.is_bool()) throw std::logic_error("unknown form of additionalProperties");
                const auto* named = schema.find("properties");
                if (!v.is_object() || rule.as_bool()) continue;
                for (const auto& [key, _] : v.members())
                    if (!named || !named->has(key)) return fault("has a field that was not asked for");
            } else if (name != "title" && name != "description" && name != "default" && name != "$defs" && name != "discriminator") {
                throw std::logic_error("unknown schema keyword " + name);
            }
        }
        return {};
    }
};

}  // namespace

std::string shape_fault(const json::Value& value, const json::Value& schema) {
    return Checker{schema}.check(value, schema, "reply");
}

}  // namespace ghn::ai
