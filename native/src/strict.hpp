// Reading a configuration table strictly: every unknown or mistyped key is refused with its exact place.
#pragma once
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"
#include "spec.hpp"
#include "util.hpp"

namespace ghn::strict {

[[noreturn]] inline void refuse(const std::string& where, const std::string& why) {
    throw SpecError(where.empty() ? why : where + ": " + why);
}

// Reads one model's fields from `raw`, refusing unknown keys (pydantic extra="forbid"),
// coercing as pydantic's lax mode does where it matters (an integer for a float field),
// and writes the defaulted dump into `out`.
class Model {
public:
    Model(const json::Value& raw, std::string where) : raw_(raw), where_(std::move(where)) {
        if (!raw.is_object()) refuse(where_, "is a table");
        out_ = json::Value::object();
    }
    const json::Value* get(const std::string& key) {
        used_.insert(key);
        return raw_.find(key);
    }
    std::string str(const std::string& key, const std::string& fallback, bool required = false) {
        const json::Value* v = get(key);
        if (!v) {
            if (required) refuse(where_ + "." + key, "is required");
            out_.set(key, fallback);
            return fallback;
        }
        if (!v->is_string()) refuse(where_ + "." + key, "is a string");
        out_.set(key, v->as_string());
        return v->as_string();
    }
    double flt(const std::string& key, double fallback, double low, bool low_inclusive, double high = 1e300) {
        const json::Value* v = get(key);
        double d = fallback;
        if (v) {
            if (!v->is_number() || v->is_bool()) refuse(where_ + "." + key, "is a number");
            d = v->as_number();
        }
        if (low_inclusive ? d < low : d <= low) refuse(where_ + "." + key, "is below its bound");
        if (d > high) refuse(where_ + "." + key, "is above its bound");
        out_.set(key, json::Value(d));
        return d;
    }
    long long integer(const std::string& key, long long fallback, long long low, long long high = (1LL << 62)) {
        const json::Value* v = get(key);
        long long n = fallback;
        if (v) {
            if (v->is_int()) n = v->as_int();
            else if (v->is_number() && v->as_number() >= static_cast<double>(low) &&
                     v->as_number() <= static_cast<double>(high) && std::trunc(v->as_number()) == v->as_number())
                n = static_cast<long long>(v->as_number());
            else refuse(where_ + "." + key, "is a whole number");
        }
        if (n < low || n > high) refuse(where_ + "." + key, "is outside " + std::to_string(low) + ".." + std::to_string(high));
        out_.set(key, json::Value(n));
        return n;
    }
    bool boolean(const std::string& key, bool fallback) {
        const json::Value* v = get(key);
        bool b = fallback;
        if (v) {
            if (!v->is_bool()) refuse(where_ + "." + key, "is true or false");
            b = v->as_bool();
        }
        out_.set(key, json::Value(b));
        return b;
    }
    std::vector<std::string> strs(const std::string& key, bool keep_when_absent = true) {
        const json::Value* v = get(key);
        std::vector<std::string> values;
        json::Value arr = json::Value::array();
        if (v) {
            if (!v->is_array()) refuse(where_ + "." + key, "is a list of strings");
            for (const auto& item : v->as_array()) {
                if (!item.is_string()) refuse(where_ + "." + key, "is a list of strings");
                values.push_back(item.as_string());
                arr.push(item.as_string());
            }
        }
        if (v || keep_when_absent) out_.set(key, arr);
        return values;
    }
    std::vector<int> ints(const std::string& key, const std::vector<int>& fallback) {
        const json::Value* v = get(key);
        std::vector<int> values = fallback;
        if (v) {
            if (!v->is_array()) refuse(where_ + "." + key, "is a list of whole numbers");
            values.clear();
            for (const auto& item : v->as_array()) {
                if (!item.is_int()) refuse(where_ + "." + key, "is a list of whole numbers");
                values.push_back(static_cast<int>(item.as_int()));
            }
        }
        json::Value arr = json::Value::array();
        for (int n : values) arr.push(json::Value(n));
        out_.set(key, arr);
        return values;
    }
    std::string literal(const std::string& key, const std::string& fallback, const std::vector<std::string>& options,
                        bool required = false) {
        std::string value = str(key, fallback, required);
        for (const auto& o : options)
            if (o == value) return value;
        refuse(where_ + "." + key, "is one of " + join(options, ", "));
    }
    void put(const std::string& key, json::Value v) { out_.set(key, std::move(v)); }
    void finish() {
        for (const auto& m : raw_.members())
            if (!used_.count(m.first)) refuse(where_ + "." + m.first, "is not a field here (extra fields are refused)");
    }
    json::Value& out() { return out_; }
    const std::string& where() const { return where_; }

private:
    const json::Value& raw_;
    std::string where_;
    json::Value out_;
    std::set<std::string> used_;
};

}  // namespace ghn::strict
