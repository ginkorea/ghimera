// Finding kept passages by their words, in any script, and merging that ranking with the one by meaning.
#pragma once
#include <cmath>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "json.hpp"
#include "strict.hpp"

namespace ghn::corpus {

struct CorpusError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

json::Value object(std::vector<std::pair<std::string, json::Value>> members);
// A record as the Python models write it (model_dump_json), so that both sides agree on its digest.
std::string record_json(const json::Value& record);
std::string record_digest(const json::Value& record);

// A table whose every key is required, as the Python models of the store have it.
class Fields : public strict::Model {
public:
    using strict::Model::Model;
    const json::Value& need(const std::string& key) {
        const auto* value = get(key);
        if (!value) strict::refuse(where() + "." + key, "is required");
        return *value;
    }
    std::string text(const std::string& key) { return str(key, "", true); }
    std::string filled(const std::string& key);
    std::string digest(const std::string& key, size_t length = 64);
    std::string one_of(const std::string& key, const std::vector<std::string>& options) { return literal(key, "", options, true); }
    long long count(const std::string& key, long long low = 1, long long high = 1LL << 62) { need(key); return integer(key, 0, low, high); }
    double above_zero(const std::string& key) { need(key); return flt(key, 0, 0, false); }
    double cosine(const std::string& key) { need(key); return flt(key, 0, -1, true, 1); }
    bool flag(const std::string& key) { need(key); return boolean(key, false); }
    std::string absolute_path(const std::string& key);
    std::vector<std::string> languages(const std::string& key);
};

struct HybridPolicy {
    json::Value record;
    long long vector_candidates = 0, lexical_candidates = 0, max_passages = 0, max_text_chars = 0, max_tokens_per_passage = 0;
    double rank_constant = 0, vector_weight = 0, lexical_weight = 0, k1 = 0, b = 0;
    bool operator==(const HybridPolicy& other) const { return record == other.record; }
};
HybridPolicy read_hybrid(const json::Value& raw, const std::string& where);

// The words of a text as they are searched: folded, and in scripts written without spaces each
// character and each pair of neighbours.
std::vector<std::string> native_tokens(const std::string& text);

struct RankedPassage {
    long long passage = 0;
    std::optional<long long> vector_rank, lexical_rank;
    double lexical_score = 0, fused_score = 0;
};

struct Ranking {
    HybridPolicy policy;
    long long passages = 0, text_chars = 0;
    std::vector<RankedPassage> rows;
    json::Value record() const;
};

class LexicalIndex {
public:
    LexicalIndex(HybridPolicy policy, const std::vector<std::pair<long long, std::string>>& passages);
    std::vector<std::string> admit_query(const std::string& text) const;  // its distinct words
    std::vector<std::pair<long long, double>> search(const std::string& text) const;
    Ranking merge(const std::string& text, const std::vector<long long>& by_meaning) const;
    const HybridPolicy& policy() const { return policy_; }

private:
    HybridPolicy policy_;
    std::vector<std::pair<long long, long long>> passages_;  // number, words
    std::unordered_map<std::string, std::vector<std::pair<size_t, long long>>> places_;
    long long text_chars_ = 0;
    double average_ = 0;
};

}  // namespace ghn::corpus
