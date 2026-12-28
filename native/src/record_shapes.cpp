#include "record_shapes.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>

#include "rx.hpp"
#include "rerank.hpp"
#include "spec.hpp"
#include "util.hpp"
#include "worker.hpp"

namespace ghn::record {

namespace {

const json::Value& shape_named(const std::string& name) {
    static const auto shapes = [] {
        const char* const written[] = {
#include "compat/record_shapes.inc"
        };
        std::map<std::string, json::Value> out;
        for (const auto* text : written) {
            auto row = json::parse(text);
            for (auto& [name, shape] : row.members()) out.emplace(std::move(name), std::move(shape));
        }
        // Optional native additions. The fourth field omits the default so that
        // old recipe digests and stored documents remain byte-compatible.
        for (auto name : {"ResearchRequest", "Harvest"})
            out.at(name).find("fields")->push(json::parse(R"(["delegation",{"t":"dict","of":"any"},{},1])"));
        out.at("Goal").find("fields")->push(json::parse(R"(["delegation_sha256","str","",1])"));
        out.at("LocatorProfile").find("fields")->push(json::parse(
            R"(["comments",{"t":"dict","of":"any"},{},1])"));
        out.at("LocatorProfile").find("fields")->push(json::parse(
            R"(["native_reader",{"t":"dict","of":"any"},{},1])"));
        out.emplace("NativeDocumentExtraction", json::parse(R"({"extra":"forbid","fields":[
            ["schema",{"t":"lit","of":["ghimera.native-document-extraction/1"]}],
            ["reader_sha256",{"t":"str","pattern":"^[a-f0-9]{64}$"}],
            ["max_input_bytes",{"t":"int","gt":0}],
            ["media",{"t":"null","of":"@DocumentMediaConfig"},null,1],
            ["languages",{"t":"list","of":{"t":"str","pattern":"^[a-z]{2}$"},"min_length":2}],
            ["language_min_chars",{"t":"int","gt":0},20],
            ["language_max_chars",{"t":"int","gt":0},3000],
            ["language_min_confidence",{"t":"float","ge":0,"le":1},0.9],
            ["language_min_margin",{"t":"float","ge":0,"le":1},0.5]
        ]})"));
        out.emplace("NativeRow", json::parse(R"({"extra":"forbid","fields":[
            ["id","str"],["text","str"],["source_sha256","str"],["parents",{"t":"list","of":"str"},[]],
            ["url","str",""]
        ]})"));
        out.at("Extracted").find("fields")->push(json::parse(
            R"(["native_rows",{"t":"list","of":"@NativeRow"},[],1])"));
        out.emplace("MediaPosition", json::parse(R"({"extra":"forbid","fields":[
            ["url","str"],["kind","str"],["source_sha256","str"],["ordinal","int"],["parent","str","",1]
        ]})"));
        out.at("Extracted").find("fields")->push(json::parse(
            R"(["media_positions",{"t":"list","of":"@MediaPosition"},[],1])"));
        out.emplace("InlineComment", json::parse(R"({"extra":"forbid","fields":[
            ["item_id","str"],["text","str"],["source_sha256","str"],["parent_id","str","",1]
        ]})"));
        out.at("Extracted").find("fields")->push(json::parse(
            R"(["comments",{"t":"list","of":"@InlineComment"},[],1])"));
        return out;
    }();
    const auto found = shapes.find(name);
    if (found == shapes.end()) throw std::logic_error("no record shape named " + name);
    return found->second;
}

bool matches(const std::string& pattern, const std::string& value) {
    static std::mutex lock;
    static std::map<std::string, std::unique_ptr<Regex>> compiled;
    std::lock_guard guard(lock);
    auto& regex = compiled[pattern];
    // Python's `$` also matches before a last newline; pydantic's does not.
    if (!regex) regex = std::make_unique<Regex>(ends_with(pattern, "$") ? pattern.substr(0, pattern.size() - 1) + "\\Z" : pattern);
    return regex->search(value).has_value();
}

json::Value read_type(const json::Value& type, const json::Value& raw, const std::string& where);

json::Value read_model(const std::string& name, const json::Value& raw, const std::string& where) {
    if (!raw.is_object()) refuse(where + " is not a record");
    if (name == "DocumentExtractionConfig" && raw.str("schema") == "ghimera.native-document-extraction/1")
        return read_model("NativeDocumentExtraction", raw, where);
    if (name == "OfflineRerankingConfig" && raw.str("schema") == "ghimera.offline-reranking/3") {
        try { return corpus::read_rerank_policy(raw, where).record; }
        catch (const std::invalid_argument& e) { refuse(e.what()); }
    }
    const auto& shape = shape_named(name);
    const auto& fields = shape.find("fields")->as_array();
    auto out = json::Value::object();
    size_t used = 0;
    for (const auto& entry : fields) {
        const auto& field = entry.as_array();
        const auto& key = field[0].as_string();
        const auto* value = raw.find(key);
        if (!value && field.size() < 3) refuse(where + "." + key + " is missing");
        used += value != nullptr;
        auto held = value ? read_type(field[1], *value, where + "." + key) : field[2];
        if (field.size() < 4 || !(held == field[2])) out.members().emplace_back(key, std::move(held));
    }
    if (used != raw.size() && shape.str("extra") == "forbid")
        for (const auto& [key, _] : raw.members())
            if (std::none_of(fields.begin(), fields.end(), [&](const auto& entry) { return entry.as_array()[0].as_string() == key; }))
                refuse(where + "." + key + " is not a field here");
    return out;
}

json::Value read_type(const json::Value& type, const json::Value& raw, const std::string& where) {
    static const json::Value plain = json::Value::object();
    const auto& bounds = type.is_object() ? type : plain;
    const auto name = type.is_string() ? type.as_string() : type.str("t");
    if (name[0] == '@') return read_model(name.substr(1), raw, where);
    const auto listed = [&](const json::Value& items) {
        const auto size = static_cast<int64_t>(items.size());
        if (size < bounds.integer("min_length") || size > bounds.integer("max_length", INT64_MAX)) refuse(where + " has a wrong length");
    };
    if (name == "any") return raw;
    if (name == "null") return raw.is_null() ? raw : read_type(*type.find("of"), raw, where);
    if (name == "str") {
        if (!raw.is_string()) refuse(where + " is not text");
        const auto& text = raw.as_string();
        if (const auto* pattern = type.find("pattern"); pattern && !matches(pattern->as_string(), text)) refuse(where + " is malformed");
        const auto size = static_cast<int64_t>(bounds.size() > 1 ? py_len(text) : 0);
        if (size < bounds.integer("min_length") || size > bounds.integer("max_length", INT64_MAX)) refuse(where + " has a wrong length");
        return raw;
    }
    if (name == "int" || name == "float") {
        if (name == "int" ? !raw.is_int() : !raw.is_number()) refuse(where + " is not " + (name == "int" ? "a whole number" : "a number"));
        const double value = raw.as_number();
        for (const auto& [bound, limit] : bounds.members()) {
            if (bound == "t") continue;
            const double at = limit.as_number();
            if (bound == "ge" ? value < at : bound == "gt" ? value <= at : bound == "le" ? value > at : value >= at) refuse(where + " is out of bounds");
        }
        return name == "int" ? raw : json::Value(value);
    }
    if (name == "bool") {
        if (!raw.is_bool()) refuse(where + " is not true or false");
        return raw;
    }
    if (name == "bytes") {
        if (!raw.is_string()) refuse(where + " is not encoded bytes");
        unpack(raw.as_string());
        return raw;
    }
    if (name == "lit") {
        for (const auto& allowed : type.find("of")->as_array())
            if (allowed.kind() == raw.kind() && allowed == raw) return raw;
        refuse(where + " is not one of its allowed values");
    }
    if (name == "union") {
        std::string why;
        for (const auto& choice : type.find("of")->as_array()) {
            try { return read_type(choice, raw, where); }
            catch (const RecordError& e) { why = e.what(); }
        }
        refuse(why);
    }
    if (name == "dict") {
        if (!raw.is_object()) refuse(where + " is not a table");
        auto out = json::Value::object();
        for (const auto& [key, value] : raw.members()) out.members().emplace_back(key, read_type(*type.find("of"), value, where + "." + key));
        return out;
    }
    if (!raw.is_array()) refuse(where + " is not a list");
    auto out = json::Value::array();
    if (name == "tuple") {
        const auto& kinds = type.find("of")->as_array();
        if (kinds.size() != raw.size()) refuse(where + " has a wrong length");
        for (size_t i = 0; i < kinds.size(); ++i) out.push(read_type(kinds[i], raw.as_array()[i], where + "." + std::to_string(i)));
        return out;
    }
    listed(raw);
    for (const auto& item : raw.as_array()) out.push(read_type(*type.find("of"), item, where + "." + std::to_string(out.size())));
    return out;
}

std::string decode(const std::string& field, char plus, char slash) {
    std::string out;
    unsigned held = 0;
    int bits = 0;
    const size_t padding = ends_with(field, "==") ? 2 : ends_with(field, "=") ? 1 : 0;
    if (field.size() % 4) refuse("encoded bytes have a wrong length");
    out.reserve(field.size() / 4 * 3);
    for (size_t i = 0; i < field.size() - padding; ++i) {
        const char c = field[i];
        const int value = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                        : c == plus ? 62 : c == slash ? 63 : -1;
        if (value < 0) refuse("encoded bytes hold a foreign character");
        held = held << 6 | static_cast<unsigned>(value);
        if ((bits += 6) >= 8) out += static_cast<char>(held >> (bits -= 8) & 0xFF);
    }
    if (held & ((1u << bits) - 1)) refuse("encoded bytes are not in their one canonical form");
    return out;
}

}  // namespace

void refuse(const std::string& why) { throw RecordError(why); }

json::Value read(const std::string& shape, const json::Value& raw) { return read_model(shape, raw, shape); }

json::Value parse(const std::string& shape, const std::string& text) {
    json::Value raw;
    try { raw = json::parse(text); }
    catch (const std::exception& e) { refuse(shape + " is not JSON: " + e.what()); }
    return read(shape, raw);
}

std::string canonical(const json::Value& record) { return canonical_bytes(record); }

std::string text(const json::Value& record) {
    json::DumpOptions options;
    options.pydantic_floats = true;
    return json::dump(record, options);
}

std::string digest(const json::Value& record) { return sha256_hex(text(record)); }

std::string pack(const std::string& bytes) {
    auto out = base64_encode(bytes);
    std::replace(out.begin(), out.end(), '+', '-');
    std::replace(out.begin(), out.end(), '/', '_');
    return out;
}

std::string unpack(const std::string& field) { return decode(field, '-', '_'); }
std::string unpack_standard(const std::string& field) { return decode(field, '+', '/'); }

bool same(const json::Value* a, const json::Value* b) {
    static const json::Value none;
    return (a ? *a : none) == (b ? *b : none);
}

bool given(const json::Value& record, const std::string& key) {
    const auto* value = record.find(key);
    return value && !value->is_null();
}

}  // namespace ghn::record
