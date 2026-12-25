// Plain structures as JSON and back, field by field, for handing them between two processes of this
// program: `fields(archive, value)` names each field once, for both directions.
#pragma once
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "json.hpp"

namespace ghn::wire {

template <class T> json::Value pack(const T& value);
template <class T> void unpack(const json::Value& from, T& to);

struct Writer {
    json::Value out = json::Value::object();
    template <class T> Writer& operator()(const char* name, const T& value) { out.set(name, pack(value)); return *this; }
};
struct Reader {
    const json::Value& from;
    template <class T> Reader& operator()(const char* name, T& value) {
        const auto* held = from.find(name);
        if (!held) throw std::runtime_error(std::string("the answer has no ") + name);
        unpack(*held, value);
        return *this;
    }
};

template <class T> struct Is : std::false_type {};
template <class T> struct Is<std::vector<T>> : std::true_type {};
template <class T> constexpr bool is_optional = false;
template <class T> constexpr bool is_optional<std::optional<T>> = true;
template <class T> constexpr bool is_tuple = false;
template <class... T> constexpr bool is_tuple<std::tuple<T...>> = true;
template <class A, class B> constexpr bool is_tuple<std::pair<A, B>> = true;

template <class T> json::Value pack(const T& value) {
    if constexpr (std::is_same_v<T, json::Value> || std::is_same_v<T, std::string> || std::is_same_v<T, bool> || std::is_same_v<T, double>) return value;
    else if constexpr (std::is_integral_v<T>) return static_cast<long long>(value);
    else if constexpr (is_optional<T>) return value ? pack(*value) : json::Value();
    else if constexpr (Is<T>::value) {
        auto out = json::Value::array();
        for (const auto& one : value) out.push(pack(one));
        return out;
    } else if constexpr (is_tuple<T>) {
        auto out = json::Value::array();
        std::apply([&](const auto&... one) { (out.push(pack(one)), ...); }, value);
        return out;
    } else {
        Writer archive;
        fields(archive, const_cast<T&>(value));
        return std::move(archive.out);
    }
}

template <class T> void unpack(const json::Value& from, T& to) {
    if constexpr (std::is_same_v<T, json::Value>) to = from;
    else if constexpr (std::is_same_v<T, std::string>) to = from.as_string();
    else if constexpr (std::is_same_v<T, bool>) to = from.as_bool();
    else if constexpr (std::is_same_v<T, double>) to = from.as_number();
    else if constexpr (std::is_integral_v<T>) to = static_cast<T>(from.as_int());
    else if constexpr (is_optional<T>) { if (from.is_null()) to.reset(); else unpack(from, to.emplace()); }
    else if constexpr (Is<T>::value) {
        to.clear();
        for (const auto& one : from.as_array()) unpack(one, to.emplace_back());
    } else if constexpr (is_tuple<T>) {
        const auto& list = from.as_array();
        if (list.size() != std::tuple_size_v<T>) throw std::runtime_error("the answer has a row of another length");
        size_t at = 0;
        std::apply([&](auto&... one) { (unpack(list[at++], one), ...); }, to);
    } else {
        Reader archive{from};
        fields(archive, to);
    }
}

}  // namespace ghn::wire
