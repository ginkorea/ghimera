#include "util.hpp"

#include <algorithm>
#include <charconv>
#include <string_view>
#include <unordered_map>

namespace ghn {
namespace {

#include "nfkc.inc"

struct Tables {
    std::unordered_map<uint32_t, std::vector<uint32_t>> parts;
    std::unordered_map<uint64_t, uint32_t> pairs;
    std::unordered_map<uint32_t, int> classes;
};

// Each row is hexadecimal: "first" or "first-last", then what it maps to.
template <typename F>
void rows(std::string_view text, F&& each) {
    std::vector<uint32_t> row;
    uint32_t last = 0;
    for (const char *p = text.data(), *end = p + text.size(); p < end;) {
        uint32_t value = 0;
        p = std::from_chars(p, end, value, 16).ptr;
        row.push_back(value);
        last = row.size() == 1 ? value : last;
        if (*p == '-') p = std::from_chars(p + 1, end, last, 16).ptr;
        if (*p++ != '|') continue;
        each(row[0], last, std::vector<uint32_t>(row.begin() + 1, row.end()));
        row.clear();
    }
}

const Tables& tables() {
    static const Tables* built = [] {
        auto* t = new Tables;
        rows(nfkc_parts, [&](uint32_t first, uint32_t last, std::vector<uint32_t> into) {
            for (auto cp = first; cp <= last; ++cp, ++into.back()) t->parts[cp] = into;
        });
        rows(nfkc_pairs, [&](uint32_t cp, uint32_t, const std::vector<uint32_t>& pair) { t->pairs[uint64_t{pair[0]} << 32 | pair[1]] = cp; });
        rows(nfkc_classes, [&](uint32_t first, uint32_t last, const std::vector<uint32_t>& value) {
            for (auto cp = first; cp <= last; ++cp) t->classes[cp] = static_cast<int>(value[0]);
        });
        return t;
    }();
    return *built;
}

constexpr uint32_t kS = 0xAC00, kL = 0x1100, kV = 0x1161, kT = 0x11A7;  // Hangul is arithmetic

uint32_t composed(const Tables& t, uint32_t a, uint32_t b) {
    if (a >= kL && a < kL + 19 && b >= kV && b < kV + 21) return kS + ((a - kL) * 21 + b - kV) * 28;
    if (a >= kS && a < kS + 11172 && (a - kS) % 28 == 0 && b > kT && b < kT + 28) return a + b - kT;
    const auto found = t.pairs.find(uint64_t{a} << 32 | b);
    return found == t.pairs.end() ? 0 : found->second;
}

}  // namespace

std::string utf8_nfkc(const std::string& s) {
    if (std::all_of(s.begin(), s.end(), [](unsigned char c) { return c < 128; })) return s;
    const auto& t = tables();
    std::vector<std::pair<uint32_t, int>> cps;
    const auto add = [&](uint32_t cp) {
        const auto found = t.classes.find(cp);
        const int order = found == t.classes.end() ? 0 : found->second;
        auto at = cps.end();
        while (order && at != cps.begin() && (at - 1)->second > order) --at;
        cps.insert(at, {cp, order});
    };
    for (const auto cp : utf8_decode(s)) {
        if (cp >= kS && cp < kS + 11172) {
            const auto n = cp - kS;
            add(kL + n / 588);
            add(kV + n % 588 / 28);
            if (n % 28) add(kT + n % 28);
        } else if (const auto found = t.parts.find(cp); found != t.parts.end()) {
            for (const auto part : found->second) add(part);
        } else add(cp);
    }
    std::vector<uint32_t> out;
    size_t starter = SIZE_MAX;
    int last = 0;
    for (const auto& [cp, order] : cps) {
        const bool open = starter != SIZE_MAX && (last < order || last == 0);
        if (const auto joined = open ? composed(t, out[starter], cp) : 0) { out[starter] = joined; continue; }
        if (!order) starter = out.size();
        last = order;
        out.push_back(cp);
    }
    return utf8_encode(out);
}

}  // namespace ghn
