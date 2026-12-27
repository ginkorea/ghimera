// A small JSON value with Python-compatible output (json.dumps(ensure_ascii=False,
// separators=(",", ":"), sort_keys=...)), so canonical forms and digests agree with the
// Python core byte for byte. Objects keep insertion order; dump() may sort keys.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace ghn::json {

class Value;
using Array = std::vector<Value>;
using Member = std::pair<std::string, Value>;

class Value {
public:
    enum class Kind { Null, Bool, Int, Float, String, Array, Object };

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool v) : v_(v) {}
    Value(int v) : v_(int64_t{v}) {}
    Value(long v) : v_(int64_t{v}) {}
    Value(long long v) : v_(int64_t{v}) {}
    Value(unsigned v) : v_(int64_t{v}) {}
    Value(unsigned long v) : v_(static_cast<int64_t>(v)) {}
    Value(unsigned long long v) : v_(static_cast<int64_t>(v)) {}
    Value(double v) : v_(v) {}
    Value(const char* v) : v_(std::string(v)) {}
    Value(std::string v) : v_(std::move(v)) {}
    Value(Array v) : v_(std::move(v)) {}

    static Value object() { Value v; v.v_ = std::vector<Member>{}; return v; }
    static Value array() { Value v; v.v_ = Array{}; return v; }

    Kind kind() const { return static_cast<Kind>(v_.index()); }
    bool is_null() const { return kind() == Kind::Null; }
    bool is_bool() const { return kind() == Kind::Bool; }
    bool is_int() const { return kind() == Kind::Int; }
    bool is_number() const { return kind() == Kind::Int || kind() == Kind::Float; }
    bool is_string() const { return kind() == Kind::String; }
    bool is_array() const { return kind() == Kind::Array; }
    bool is_object() const { return kind() == Kind::Object; }

    bool as_bool() const { need(Kind::Bool, "a boolean"); return std::get<bool>(v_); }
    int64_t as_int() const { need(Kind::Int, "an integer"); return std::get<int64_t>(v_); }
    double as_number() const {
        if (kind() == Kind::Int) return static_cast<double>(std::get<int64_t>(v_));
        need(Kind::Float, "a number");
        return std::get<double>(v_);
    }
    const std::string& as_string() const { need(Kind::String, "a string"); return std::get<std::string>(v_); }
    const Array& as_array() const { need(Kind::Array, "an array"); return std::get<Array>(v_); }
    Array& as_array() { need(Kind::Array, "an array"); return std::get<Array>(v_); }
    const std::vector<Member>& members() const { need(Kind::Object, "an object"); return std::get<std::vector<Member>>(v_); }
    std::vector<Member>& members() { need(Kind::Object, "an object"); return std::get<std::vector<Member>>(v_); }

    // Object access. set() replaces an existing key in place (keeps its position).
    Value& set(const std::string& key, Value v);
    const Value* find(std::string_view key) const;
    Value* find(std::string_view key);
    bool has(std::string_view key) const { return find(key) != nullptr; }
    bool erase(std::string_view key);
    void push(Value v) { as_array().push_back(std::move(v)); }
    size_t size() const { return is_array() ? as_array().size() : is_object() ? members().size() : 0; }

    // Convenience readers with defaults (for objects).
    std::string str(std::string_view key, const std::string& fallback = "") const;
    int64_t integer(std::string_view key, int64_t fallback = 0) const;

    bool operator==(const Value& other) const;

private:
    void need(Kind k, const char* what) const {
        if (kind() != k) throw std::runtime_error(std::string("json: value is not ") + what);
    }
    // index order is Kind's order: Null, Bool, Int, Float, String, Array, Object
    std::variant<std::monostate, bool, int64_t, double, std::string, Array, std::vector<Member>> v_;
};

struct DumpOptions {
    bool sort_keys = false;
    bool ensure_ascii = false;
    bool space_after_separator = false;
    bool pydantic_floats = false;  // 1e-5 as 0.00001 and 1e-07 as 1e-7, as model_dump_json writes them
};

std::string dump(const Value& v, const DumpOptions& options = {});
Value parse(const std::string& text);  // throws std::runtime_error on malformed input
// Python's repr() of a float (shortest round-trip, "4.0", "1e+16", "1.5e-05").
std::string python_float(double d);
// A JSON string literal (quotes included), as Python's json.dumps writes it.
std::string quote(const std::string& s, bool ensure_ascii = false);

}  // namespace ghn::json
