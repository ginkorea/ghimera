// A small JSON value with Python-compatible output (json.dumps(ensure_ascii=False,
// separators=(",", ":"), sort_keys=...)), so canonical forms and digests agree with the
// Python core byte for byte. Objects keep insertion order; dump() may sort keys.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>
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
    Value(bool v) : kind_(Kind::Bool), b_(v) {}
    Value(int v) : kind_(Kind::Int), i_(v) {}
    Value(long v) : kind_(Kind::Int), i_(v) {}
    Value(long long v) : kind_(Kind::Int), i_(v) {}
    Value(unsigned v) : kind_(Kind::Int), i_(v) {}
    Value(unsigned long v) : kind_(Kind::Int), i_(static_cast<int64_t>(v)) {}
    Value(unsigned long long v) : kind_(Kind::Int), i_(static_cast<int64_t>(v)) {}
    Value(double v) : kind_(Kind::Float), d_(v) {}
    Value(const char* v) : kind_(Kind::String), s_(v) {}
    Value(std::string v) : kind_(Kind::String), s_(std::move(v)) {}
    Value(Array v) : kind_(Kind::Array), a_(std::move(v)) {}

    static Value object() { Value v; v.kind_ = Kind::Object; return v; }
    static Value array() { Value v; v.kind_ = Kind::Array; return v; }

    Kind kind() const { return kind_; }
    bool is_null() const { return kind_ == Kind::Null; }
    bool is_bool() const { return kind_ == Kind::Bool; }
    bool is_int() const { return kind_ == Kind::Int; }
    bool is_number() const { return kind_ == Kind::Int || kind_ == Kind::Float; }
    bool is_string() const { return kind_ == Kind::String; }
    bool is_array() const { return kind_ == Kind::Array; }
    bool is_object() const { return kind_ == Kind::Object; }

    bool as_bool() const { need(Kind::Bool, "a boolean"); return b_; }
    int64_t as_int() const { need(Kind::Int, "an integer"); return i_; }
    double as_number() const {
        if (kind_ == Kind::Int) return static_cast<double>(i_);
        need(Kind::Float, "a number");
        return d_;
    }
    const std::string& as_string() const { need(Kind::String, "a string"); return s_; }
    const Array& as_array() const { need(Kind::Array, "an array"); return a_; }
    Array& as_array() { need(Kind::Array, "an array"); return a_; }
    const std::vector<Member>& members() const { need(Kind::Object, "an object"); return o_; }
    std::vector<Member>& members() { need(Kind::Object, "an object"); return o_; }

    // Object access. set() replaces an existing key in place (keeps its position).
    Value& set(const std::string& key, Value v);
    const Value* find(const std::string& key) const;
    Value* find(const std::string& key);
    bool has(const std::string& key) const { return find(key) != nullptr; }
    bool erase(const std::string& key);
    void push(Value v) { need(Kind::Array, "an array"); a_.push_back(std::move(v)); }
    size_t size() const { return kind_ == Kind::Array ? a_.size() : kind_ == Kind::Object ? o_.size() : 0; }

    // Convenience readers with defaults (for objects).
    std::string str(const std::string& key, const std::string& fallback = "") const;
    int64_t integer(const std::string& key, int64_t fallback = 0) const;

    bool operator==(const Value& other) const;

private:
    void need(Kind k, const char* what) const {
        if (kind_ != k) throw std::runtime_error(std::string("json: value is not ") + what);
    }
    Kind kind_ = Kind::Null;
    bool b_ = false;
    int64_t i_ = 0;
    double d_ = 0.0;
    std::string s_;
    Array a_;
    std::vector<Member> o_;
};

struct DumpOptions {
    bool sort_keys = false;
    bool ensure_ascii = false;
};

std::string dump(const Value& v, const DumpOptions& options = {});
Value parse(const std::string& text);  // throws std::runtime_error on malformed input
// Python's repr() of a float (shortest round-trip, "4.0", "1e+16", "1.5e-05").
std::string python_float(double d);
// A JSON string literal (quotes included), as Python's json.dumps writes it.
std::string quote(const std::string& s, bool ensure_ascii = false);

}  // namespace ghn::json
