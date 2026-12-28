#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace ghn::json {

Value& Value::set(const std::string& key, Value v) {
    if (is_null()) v_ = std::vector<Member>{};
    auto& o = members();
    for (auto& m : o)
        if (m.first == key) { m.second = std::move(v); return m.second; }
    o.emplace_back(key, std::move(v));
    return o.back().second;
}

const Value* Value::find(std::string_view key) const {
    if (!is_object()) return nullptr;
    for (const auto& m : members())
        if (m.first == key) return &m.second;
    return nullptr;
}

Value* Value::find(std::string_view key) {
    if (!is_object()) return nullptr;
    for (auto& m : members())
        if (m.first == key) return &m.second;
    return nullptr;
}

bool Value::erase(std::string_view key) {
    if (!is_object()) return false;
    auto& o = members();
    for (auto it = o.begin(); it != o.end(); ++it)
        if (it->first == key) { o.erase(it); return true; }
    return false;
}

std::string Value::str(std::string_view key, const std::string& fallback) const {
    const Value* v = find(key);
    return v && v->is_string() ? v->as_string() : fallback;
}

int64_t Value::integer(std::string_view key, int64_t fallback) const {
    const Value* v = find(key);
    return v && v->is_int() ? v->as_int() : fallback;
}

bool Value::operator==(const Value& other) const {
    if (is_number() && other.is_number()) {
        if (is_int() && other.is_int()) return as_int() == other.as_int();
        return as_number() == other.as_number();
    }
    if (kind() != other.kind()) return false;
    switch (kind()) {
        case Kind::Null: return true;
        case Kind::Bool: return as_bool() == other.as_bool();
        case Kind::String: return as_string() == other.as_string();
        case Kind::Array: return as_array() == other.as_array();
        case Kind::Object: {
            if (members().size() != other.members().size()) return false;
            for (const auto& m : members()) {
                const Value* v = other.find(m.first);
                if (!v || !(*v == m.second)) return false;
            }
            return true;
        }
        default: return false;
    }
}

std::string python_float(double d) {
    if (std::isnan(d) || std::isinf(d)) throw std::runtime_error("json: NaN and infinity are not JSON");
    if (d == 0.0) return std::signbit(d) ? "-0.0" : "0.0";
    char buf[64];
    auto res = std::to_chars(buf, buf + sizeof buf, d, std::chars_format::scientific);
    std::string sci(buf, res.ptr);  // e.g. "-1.2345e+02"
    bool negative = sci[0] == '-';
    if (negative) sci.erase(0, 1);
    size_t epos = sci.find('e');
    std::string mant = sci.substr(0, epos);
    int exp = std::stoi(sci.substr(epos + 1));
    std::string digits;
    for (char c : mant) if (c != '.') digits += c;
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
    std::string out;
    if (exp >= -4 && exp < 16) {  // Python repr: fixed notation when -4 <= exp < 16
        int point = exp + 1;           // digits before the decimal point
        if (point <= 0) {
            out = "0." + std::string(static_cast<size_t>(-point), '0') + digits;
        } else if (static_cast<size_t>(point) >= digits.size()) {
            out = digits + std::string(static_cast<size_t>(point) - digits.size(), '0') + ".0";
        } else {
            out = digits.substr(0, static_cast<size_t>(point)) + "." + digits.substr(static_cast<size_t>(point));
        }
    } else {
        out = digits.substr(0, 1);
        if (digits.size() > 1) out += "." + digits.substr(1);
        char e[16];
        std::snprintf(e, sizeof e, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        out += e;
    }
    return negative ? "-" + out : out;
}

namespace {

void append_utf16_escape(std::string& out, unsigned cp) {
    char buf[8];
    std::snprintf(buf, sizeof buf, "\\u%04x", cp);
    out += buf;
}

// Decode one UTF-8 code point at s[i]; advances i. Invalid bytes decode as U+FFFD.
unsigned decode_utf8(const std::string& s, size_t& i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) { ++i; return c; }
    int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : -1;
    if (extra < 0) {
        ++i;
        return 0xFFFD;
    }
    unsigned cp = c & (0x3F >> extra);
    for (int k = 1; k <= extra; ++k) {
        if (i + static_cast<size_t>(k) >= s.size()) { ++i; return 0xFFFD; }
        unsigned char cc = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
        if ((cc & 0xC0) != 0x80) { ++i; return 0xFFFD; }
        cp = (cp << 6) | (cc & 0x3F);
    }
    i += static_cast<size_t>(extra) + 1;
    return cp;
}

void append_quoted(std::string& out, const std::string& s, bool ensure_ascii) {
    out += '"';
    size_t start = 0;
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c >= 0x20 && c != '"' && c != '\\' && (!ensure_ascii || c < 0x80)) {
            ++i;
            continue;
        }
        out.append(s, start, i - start);
        if (c < 0x80) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                default: append_utf16_escape(out, c);
            }
            ++i;
        } else {
            unsigned cp = decode_utf8(s, i);
            if (cp >= 0x10000) {
                cp -= 0x10000;
                append_utf16_escape(out, 0xD800 + (cp >> 10));
                append_utf16_escape(out, 0xDC00 + (cp & 0x3FF));
            } else {
                append_utf16_escape(out, cp);
            }
        }
        start = i;
    }
    out.append(s, start);
    out += '"';
}

std::string pydantic_float(double d) {
    const auto text = python_float(d);
    const auto e = text.find('e');
    if (e == std::string::npos) return text;
    const int exponent = std::stoi(text.substr(e + 1));
    if (exponent != -5) return text.substr(0, e + 2) + std::to_string(std::abs(exponent));
    std::string digits = text.substr(0, e);
    std::erase(digits, '.');
    return digits[0] == '-' ? "-0.0000" + digits.substr(1) : "0.0000" + digits;
}

void dump_into(std::string& out, const Value& v, const DumpOptions& o) {
    switch (v.kind()) {
        case Value::Kind::Null: out += "null"; break;
        case Value::Kind::Bool: out += v.as_bool() ? "true" : "false"; break;
        case Value::Kind::Int: out += std::to_string(v.as_int()); break;
        case Value::Kind::Float: out += o.pydantic_floats ? pydantic_float(v.as_number()) : python_float(v.as_number()); break;
        case Value::Kind::String: append_quoted(out, v.as_string(), o.ensure_ascii); break;
        case Value::Kind::Array: {
            out += '[';
            bool first = true;
            for (const auto& item : v.as_array()) {
                if (!first) out += o.space_after_separator ? ", " : ",";
                first = false;
                dump_into(out, item, o);
            }
            out += ']';
            break;
        }
        case Value::Kind::Object: {
            out += '{';
            bool first = true;
            auto member = [&](const Member& m) {
                if (!first) out += o.space_after_separator ? ", " : ",";
                first = false;
                append_quoted(out, m.first, o.ensure_ascii);
                out += o.space_after_separator ? ": " : ":";
                dump_into(out, m.second, o);
            };
            if (o.sort_keys) {
                std::vector<const Member*> order;
                order.reserve(v.members().size());
                for (const auto& m : v.members()) order.push_back(&m);
                // UTF-8 byte order is code point order, which is Python's str order.
                std::stable_sort(order.begin(), order.end(),
                                 [](const Member* a, const Member* b) { return a->first < b->first; });
                for (const auto* m : order) member(*m);
            } else {
                for (const auto& m : v.members()) member(m);
            }
            out += '}';
            break;
        }
    }
}

struct Parser {
    const std::string& t;
    size_t i = 0;
    int depth = 0;

    [[noreturn]] void fail(const char* what) const {
        throw std::runtime_error(std::string("json: ") + what + " at offset " + std::to_string(i));
    }
    void ws() {
        while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t')) ++i;
    }
    bool literal(const char* word) {
        size_t n = std::strlen(word);
        if (t.compare(i, n, word) == 0) { i += n; return true; }
        return false;
    }
    static void put_utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    unsigned hex4() {
        if (i + 4 > t.size()) fail("short \\u escape");
        unsigned v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = t[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
            else fail("bad \\u escape");
        }
        return v;
    }
    std::string string() {
        if (t[i] != '"') fail("expected a string");
        ++i;
        std::string out;
        while (true) {
            if (i >= t.size()) fail("unterminated string");
            char c = t[i++];
            if (c == '"') break;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') { out += c; continue; }
            if (i >= t.size()) fail("unterminated escape");
            char e = t[i++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned cp = hex4();
                    if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= t.size() && t[i] == '\\' && t[i + 1] == 'u') {
                        size_t save = i;
                        i += 2;
                        unsigned lo = hex4();
                        if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else i = save;
                    }
                    put_utf8(out, cp);
                    break;
                }
                default: fail("bad escape");
            }
        }
        return out;
    }
    Value number() {
        size_t start = i;
        if (t[i] == '-') ++i;
        bool is_float = false;
        while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) ++i;
        if (i < t.size() && t[i] == '.') { is_float = true; ++i; while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) ++i; }
        if (i < t.size() && (t[i] == 'e' || t[i] == 'E')) {
            is_float = true;
            ++i;
            if (i < t.size() && (t[i] == '+' || t[i] == '-')) ++i;
            while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) ++i;
        }
        std::string text = t.substr(start, i - start);
        if (text.empty() || text == "-") fail("bad number");
        if (!is_float) {
            int64_t v = 0;
            auto r = std::from_chars(text.data(), text.data() + text.size(), v);
            if (r.ec == std::errc()) return Value(static_cast<long long>(v));
        }
        double d = 0;
        auto r = std::from_chars(text.data(), text.data() + text.size(), d);
        if (r.ec != std::errc()) fail("bad number");
        return Value(d);
    }
    Value value() {
        if (++depth > 200) fail("nested too deeply");
        ws();
        if (i >= t.size()) fail("unexpected end");
        Value out;
        char c = t[i];
        if (c == '{') {
            ++i;
            out = Value::object();
            ws();
            if (i < t.size() && t[i] == '}') { ++i; }
            else {
                while (true) {
                    ws();
                    std::string key = string();
                    ws();
                    if (i >= t.size() || t[i] != ':') fail("expected ':'");
                    ++i;
                    out.members().emplace_back(std::move(key), value());
                    ws();
                    if (i < t.size() && t[i] == ',') { ++i; continue; }
                    if (i < t.size() && t[i] == '}') { ++i; break; }
                    fail("expected ',' or '}'");
                }
            }
        } else if (c == '[') {
            ++i;
            out = Value::array();
            ws();
            if (i < t.size() && t[i] == ']') { ++i; }
            else {
                while (true) {
                    out.push(value());
                    ws();
                    if (i < t.size() && t[i] == ',') { ++i; continue; }
                    if (i < t.size() && t[i] == ']') { ++i; break; }
                    fail("expected ',' or ']'");
                }
            }
        } else if (c == '"') {
            out = Value(string());
        } else if (literal("true")) {
            out = Value(true);
        } else if (literal("false")) {
            out = Value(false);
        } else if (literal("null")) {
            out = Value();
        } else {
            out = number();
        }
        --depth;
        return out;
    }
};

}  // namespace

std::string quote(const std::string& s, bool ensure_ascii) {
    std::string out;
    out.reserve(s.size() + 2);
    append_quoted(out, s, ensure_ascii);
    return out;
}

std::string dump(const Value& v, const DumpOptions& options) {
    std::string out;
    dump_into(out, v, options);
    return out;
}

Value parse(const std::string& text) {
    Parser p{text};
    Value v = p.value();
    p.ws();
    if (p.i != text.size()) p.fail("trailing data");
    return v;
}

}  // namespace ghn::json
