#include "retrieval.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <string_view>

#include "util.hpp"

namespace ghn::corpus {
namespace {

#include "words.inc"

class CharacterSet {
public:
    explicit CharacterSet(std::string_view text) {
        for (const char *p = text.data(), *end = p + text.size(); p < end; ++p) {
            uint32_t first = 0, last = 0;
            p = std::from_chars(p, end, first, 16).ptr;
            last = first;
            if (*p == '-') p = std::from_chars(p + 1, end, last, 16).ptr;
            ranges_.emplace_back(last, first);
        }
    }
    bool holds(uint32_t cp) const {
        const auto at = std::lower_bound(ranges_.begin(), ranges_.end(), std::pair<uint32_t, uint32_t>{cp, 0});
        return at != ranges_.end() && at->second <= cp;
    }

private:
    std::vector<std::pair<uint32_t, uint32_t>> ranges_;  // last, first
};

std::string record_float(double value) {
    auto text = json::python_float(value);
    const auto e = text.find("e-0");
    if (e == std::string::npos) return text;
    if (text[e + 3] != '5') return text.erase(e + 2, 1);
    const std::string sign = text[0] == '-' ? "-" : "";
    std::string digits;
    for (const char c : text.substr(0, e))
        if (c != '-' && c != '.') digits += c;
    return sign + "0.0000" + digits;
}

void write(std::string& out, const json::Value& value) {
    using Kind = json::Value::Kind;
    if (value.kind() == Kind::Float) out += record_float(value.as_number());
    else if (value.is_array()) {
        out += '[';
        for (const auto& one : value.as_array()) {
            if (&one != &value.as_array().front()) out += ',';
            write(out, one);
        }
        out += ']';
    } else if (value.is_object()) {
        out += '{';
        for (const auto& [key, one] : value.members()) {
            if (&one != &value.members().front().second) out += ',';
            out += json::quote(key) + ":";
            write(out, one);
        }
        out += '}';
    } else out += json::dump(value);
}

}  // namespace

json::Value object(std::vector<std::pair<std::string, json::Value>> members) {
    auto out = json::Value::object();
    out.members() = std::move(members);
    return out;
}

std::string record_json(const json::Value& record) {
    std::string out;
    write(out, record);
    return out;
}

std::string record_digest(const json::Value& record) { return sha256_hex(record_json(record)); }

std::string Fields::filled(const std::string& key) {
    const auto value = text(key);
    if (py_strip(value).empty()) strict::refuse(where() + "." + key, "is not empty");
    return value;
}

std::string Fields::digest(const std::string& key, size_t length) {
    const auto value = text(key);
    if (value.size() != length || value.find_first_not_of("0123456789abcdef") != std::string::npos)
        strict::refuse(where() + "." + key, "is " + std::to_string(length) + " lower-case hexadecimal digits");
    return value;
}

std::string Fields::absolute_path(const std::string& key) {
    auto value = text(key);
    while (value.size() > 1 && value.back() == '/') value.pop_back();
    const auto parts = split(value, '/');
    if (value.size() < 2 || value[0] != '/' || std::count(parts.begin(), parts.end(), "..")) strict::refuse(where() + "." + key, "is a full path, not / and without ..");
    put(key, value);
    return value;
}

std::vector<std::string> Fields::languages(const std::string& key) {
    need(key);
    const auto values = strs(key);
    if (std::set<std::string>(values.begin(), values.end()).size() != values.size() ||
        std::any_of(values.begin(), values.end(), [](const auto& one) { return py_strip(one).empty(); }))
        strict::refuse(where() + "." + key, "names each language once");
    return values;
}

HybridPolicy read_hybrid(const json::Value& raw, const std::string& where) {
    Fields m(raw, where);
    HybridPolicy p;
    m.one_of("schema", {"ghimera.hybrid-retrieval/1"});
    m.one_of("tokenizer", {"unicode_words_and_script_bigrams/1"});
    m.one_of("reranker", {"weighted_reciprocal_rank_fusion/1"});
    p.vector_candidates = m.count("vector_candidates");
    p.lexical_candidates = m.count("lexical_candidates");
    p.max_passages = m.count("max_passages");
    p.max_text_chars = m.count("max_text_chars");
    p.max_tokens_per_passage = m.count("max_tokens_per_passage");
    p.rank_constant = m.above_zero("rank_constant");
    p.vector_weight = m.above_zero("vector_weight");
    p.lexical_weight = m.above_zero("lexical_weight");
    p.k1 = m.above_zero("bm25_k1");
    m.need("bm25_b");
    p.b = m.flt("bm25_b", 0, 0, true, 1);
    m.finish();
    p.record = m.out();
    return p;
}

std::vector<std::string> native_tokens(const std::string& text) {
    static const CharacterSet words(word_characters), paired(paired_characters);
    std::vector<std::string> out;
    std::vector<uint32_t> word;
    bool pairs = false;
    const auto close = [&] {
        if (pairs) {
            for (const auto cp : word) out.push_back(utf8_encode(cp));
            for (size_t i = 0; i + 1 < word.size(); ++i) out.push_back(utf8_encode(word[i]) + utf8_encode(word[i + 1]));
        } else if (!word.empty()) out.push_back(utf8_encode(word));
        word.clear();
        pairs = false;
    };
    for (const auto cp : utf8_decode(utf8_casefold(utf8_nfkc(text)))) {
        if (!words.holds(cp)) { close(); continue; }
        word.push_back(cp);
        pairs = pairs || paired.holds(cp);
    }
    close();
    return out;
}

json::Value Ranking::record() const {
    auto ranked = json::Value::array();
    const auto rank = [](const std::optional<long long>& value) { return value ? json::Value(*value) : json::Value(); };
    for (const auto& row : rows)
        ranked.push(object({{"passage_id", row.passage}, {"vector_rank", rank(row.vector_rank)}, {"lexical_rank", rank(row.lexical_rank)},
                            {"lexical_score", row.lexical_score}, {"fused_score", row.fused_score}}));
    return object({{"schema", "ghimera.retrieval-evidence/1"}, {"policy", policy.record}, {"passage_count", passages},
                   {"text_chars", text_chars}, {"ranking", std::move(ranked)}});
}

LexicalIndex::LexicalIndex(HybridPolicy policy, const std::vector<std::pair<long long, std::string>>& passages) : policy_(std::move(policy)) {
    long long all = 0;
    for (const auto& [id, text] : passages) {
        text_chars_ += static_cast<long long>(py_len(text));
        if (static_cast<long long>(passages_.size()) == policy_.max_passages || text_chars_ > policy_.max_text_chars)
            throw CorpusError("the store holds more passages or text than max_passages or max_text_chars of the word search allows");
        const auto tokens = native_tokens(text);
        if (static_cast<long long>(tokens.size()) > policy_.max_tokens_per_passage)
            throw CorpusError("passage " + std::to_string(id) + " has more words than max_tokens_per_passage");
        std::unordered_map<std::string, long long> counts;
        for (const auto& token : tokens) ++counts[token];
        for (const auto& [token, n] : counts) places_[token].emplace_back(passages_.size(), n);
        passages_.emplace_back(id, tokens.size());
        all += static_cast<long long>(tokens.size());
    }
    average_ = static_cast<double>(all) / static_cast<double>(std::max<size_t>(1, passages_.size()));
}

std::vector<std::string> LexicalIndex::admit_query(const std::string& text) const {
    const auto tokens = native_tokens(text);
    const std::set<std::string> distinct(tokens.begin(), tokens.end());
    if (static_cast<long long>(distinct.size()) > policy_.max_tokens_per_passage) throw CorpusError("the question has more words than max_tokens_per_passage");
    return {distinct.begin(), distinct.end()};
}

std::vector<std::pair<long long, double>> LexicalIndex::search(const std::string& text) const {
    std::map<size_t, double> scores;
    const auto size = static_cast<double>(passages_.size());
    for (const auto& word : admit_query(text)) {
        const auto found = places_.find(word);
        if (found == places_.end()) continue;
        const auto frequency = static_cast<double>(found->second.size());
        const double inverse = std::log(1 + (size - frequency + 0.5) / (frequency + 0.5));
        for (const auto& [at, count] : found->second) {
            const auto tf = static_cast<double>(count);
            scores[at] += inverse * tf * (policy_.k1 + 1) /
                          (tf + policy_.k1 * (1 - policy_.b + policy_.b * static_cast<double>(passages_[at].second) / average_));
        }
    }
    std::vector<std::pair<long long, double>> out;
    for (const auto& [at, score] : scores)
        if (score > 0) out.emplace_back(passages_[at].first, score);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
    if (out.size() > static_cast<size_t>(policy_.lexical_candidates)) out.resize(static_cast<size_t>(policy_.lexical_candidates));
    return out;
}

Ranking LexicalIndex::merge(const std::string& text, const std::vector<long long>& by_meaning) const {
    std::map<long long, RankedPassage> rows;
    long long rank = 0;
    for (const auto id : by_meaning) {
        auto& row = rows[id];
        row.vector_rank = ++rank;
        row.fused_score = policy_.vector_weight / (policy_.rank_constant + static_cast<double>(rank));
    }
    rank = 0;
    for (const auto& [id, score] : search(text)) {
        auto& row = rows[id];
        row.lexical_rank = ++rank;
        row.lexical_score = score;
        row.fused_score += policy_.lexical_weight / (policy_.rank_constant + static_cast<double>(rank));
    }
    Ranking out{policy_, static_cast<long long>(passages_.size()), text_chars_, {}};
    for (auto& [id, row] : rows) {
        row.passage = id;
        out.rows.push_back(row);
    }
    std::stable_sort(out.rows.begin(), out.rows.end(), [](const auto& a, const auto& b) { return a.fused_score > b.fused_score; });
    return out;
}

}  // namespace ghn::corpus
