#include "copies.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <unordered_map>

#include "rx.hpp"
#include "state.hpp"
#include "url.hpp"
#include "util.hpp"

namespace ghn {
namespace {

std::string copies_scope(const std::string& watch, const std::string& main_key) { return "copies_of:" + watch + ":" + main_key; }

std::string normalized(const std::string& text) { return collapse(utf8_casefold(utf8_nfkc(text))); }

std::string numbers(const std::string& text) {
    static const Regex number(R"(\d+(?:[.,]\d+)*)");
    std::string all;
    for (const auto& found : number.finditer(text)) all += found.group(0) + "\n";
    return sha256_hex(all);
}

json::Value written(const MainCopy& c, const std::string& rules) {
    auto v = json::Value::object();
    v.set("rules_sha256", rules);
    v.set("item_id", c.item_id);
    v.set("url", c.url);
    v.set("source_sha256", c.source_sha256);
    v.set("text_sha256", c.print.text_sha256);
    v.set("title_sha256", c.print.title_sha256);
    v.set("numbers_sha256", c.print.numbers_sha256);
    v.set("language", c.print.language);
    v.set("simhash", std::to_string(c.print.simhash));
    v.set("chars", c.print.chars);
    v.set("order", c.order);
    return v;
}

}  // namespace

std::string without_tracking(const std::string& url, const SamePage& rules) {
    auto parts = url_split(url);
    if (!parts.has_query) return url;
    std::vector<std::string> kept;
    for (const auto& pair : split(parts.query, '&')) {
        const auto name = ascii_lower(pair.substr(0, pair.find('=')));
        const bool tracks = std::find(rules.tracking_parameters.begin(), rules.tracking_parameters.end(), name) != rules.tracking_parameters.end() ||
            std::any_of(rules.tracking_prefixes.begin(), rules.tracking_prefixes.end(), [&](const auto& prefix) { return starts_with(name, prefix); });
        if (!tracks) kept.push_back(pair);
    }
    if (kept.size() == split(parts.query, '&').size()) return url;
    parts.query = join(kept, "&");
    parts.has_query = !kept.empty();
    return url_unsplit(parts);
}

uint64_t simhash(const std::string& text, int shingle_chars) {
    const auto cps = utf8_decode(text);
    const auto width = static_cast<size_t>(shingle_chars);
    std::unordered_map<std::string, int> features;
    for (size_t at = 0; at < (cps.size() > width ? cps.size() - width + 1 : 1); ++at)
        ++features[utf8_encode(std::vector<uint32_t>(cps.begin() + static_cast<long>(at),
                                                     cps.begin() + static_cast<long>(std::min(cps.size(), at + width))))];
    std::array<long long, 64> votes{};
    for (const auto& [feature, weight] : features) {
        const auto value = std::stoull(sha256_hex(feature).substr(0, 16), nullptr, 16);
        for (size_t bit = 0; bit < 64; ++bit) votes[bit] += value >> bit & 1 ? weight : -weight;
    }
    uint64_t out = 0;
    for (size_t bit = 0; bit < 64; ++bit) if (votes[bit] > 0) out |= uint64_t{1} << bit;
    return out;
}

TextPrint text_print(const std::string& title, const std::string& text, const std::string& language, const SamePage& rules) {
    const auto whole = normalized(text);
    TextPrint p;
    p.text_sha256 = sha256_hex(whole);
    p.title_sha256 = sha256_hex(normalized(title));
    p.numbers_sha256 = numbers(whole);
    p.language = language;
    p.chars = py_len(whole);
    // The digest and the numbers cover the whole text; the near-copy print reads a bounded part.
    p.simhash = simhash(normalized(py_prefix(text, static_cast<size_t>(rules.max_text_chars))), rules.shingle_chars);
    return p;
}

CopyIndex::CopyIndex(State& state, const std::string& watch, const SamePage& rules) : state_(state), watch_(watch), rules_(rules) {
    std::string after;
    for (;;) {
        const auto page = state_.control_list(scope(watch_), after, 500);
        for (const auto& [key, value] : page) {
            const auto v = json::parse(value);
            after = key;
            if (v.str("rules_sha256") != rules_.revision) { state_.control_erase(scope(watch_), key); continue; }
            MainCopy c{key, v.str("item_id"), v.str("url"), v.str("source_sha256"),
                       {v.str("text_sha256"), v.str("title_sha256"), v.str("numbers_sha256"), v.str("language"),
                        std::stoull(v.str("simhash")), static_cast<size_t>(v.integer("chars"))}, v.integer("order")};
            order_[c.order] = key;
            held_.emplace(key, std::move(c));
        }
        if (page.size() < 500) break;
    }
}

std::optional<std::pair<int, CopyMatch>> compare_copies(const MainCopy& c, const std::string& source, const TextPrint& print, const SamePage& rules) {
    const auto near_chars = static_cast<size_t>(rules.min_near_chars);
    const int distance = std::popcount(print.simhash ^ c.print.simhash);
    // A few words can be alike on pages that are not ("Read the PDF"), so the titles must agree too.
    const bool telling = print.chars >= near_chars || c.print.title_sha256 == print.title_sha256;
    if (!source.empty() && c.source_sha256 == source && telling) return {{-2, {c, "content_sha256", distance}}};
    if (c.print.language != print.language) return std::nullopt;
    if (c.print.text_sha256 == print.text_sha256 && telling) return {{-1, {c, "normalized_text", distance}}};
    if (distance <= rules.max_hamming_distance && std::min(print.chars, c.print.chars) >= near_chars && c.print.numbers_sha256 == print.numbers_sha256 &&
        static_cast<double>(std::min(print.chars, c.print.chars)) / static_cast<double>(std::max(print.chars, c.print.chars)) >= rules.min_length_ratio)
        return {{distance, {c, "simhash", distance}}};
    return std::nullopt;
}

std::optional<CopyMatch> CopyIndex::match(const std::string& key, const std::string& source, const TextPrint& print) const {
    std::optional<std::pair<int, CopyMatch>> best;  // same bytes, then same text, then the nearest; the earliest of equals
    for (const auto& [order, held_key] : order_) {
        if (held_key == key) continue;
        auto one = compare_copies(held_.at(held_key), source, print, rules_);
        if (one && (!best || one->first < best->first)) best = std::move(one);
    }
    return best ? std::optional(std::move(best->second)) : std::nullopt;
}

std::optional<CopyMatch> CopyIndex::same_address(const std::string& key, const std::string& canonical_key) const {
    for (const auto& main : {canonical_key, state_.control_get("canonical_links:" + watch_, canonical_key).value_or("")})
        if (const auto held = held_.find(main); main != key && held != held_.end()) return CopyMatch{held->second, "canonical_link", 0};
    return std::nullopt;
}

void CopyIndex::names_address(const std::string& key, const std::string& canonical_key) {
    state_.control_set("canonical_links:" + watch_, canonical_key, key);
}

void CopyIndex::put(MainCopy main) {
    if (const auto held = held_.find(main.key); held != held_.end()) main.order = held->second.order;
    else main.order = order_.empty() ? 1 : order_.rbegin()->first + 1;
    state_.control_set(scope(watch_), main.key, json::dump(written(main, rules_.revision)));
    order_[main.order] = main.key;
    const auto key = main.key;
    held_.insert_or_assign(key, std::move(main));
    while (held_.size() > static_cast<size_t>(rules_.max_index_documents)) erase(std::string(order_.begin()->second));
}

void CopyIndex::erase(const std::string& key) {
    const auto held = held_.find(key);
    if (held == held_.end()) return;
    state_.control_erase(scope(watch_), key);
    state_.control_clear(copies_scope(watch_, key));
    order_.erase(held->second.order);
    held_.erase(held);
}

void CopyIndex::note_copy(const std::string& main_key, const std::string& url, const std::string& reason) {
    state_.control_set(copies_scope(watch_, main_key), url, reason);
}

json::Value CopyIndex::copies_of(State& state, const std::string& watch, const std::string& main_key) {
    auto out = json::Value::array();
    for (const auto& [url, reason] : state.control_list(copies_scope(watch, main_key), "", 50)) {
        auto one = json::Value::object();
        one.set("url", url);
        one.set("reason", reason);
        out.push(std::move(one));
    }
    return out;
}

}  // namespace ghn
