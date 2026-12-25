// Judging a long page on its best passages instead of its beginning ([document_judgment]): which
// scored passages a judge is shown, proof of where they came from, and what becomes of the judge's word.
#pragma once
#include <string>
#include <vector>

#include "evidence.hpp"
#include "run_steps.hpp"

namespace ghn::ai {

struct JudgmentRules {
    std::string schema;
    long long max_windows = 0, first_look_max_chars = 0, expanded_look_max_chars = 0, padding_chars = 0;
    double keep_at_or_above = 0.80;  // a page this close to the question is background even when called unrelated
    json::Value record;
};
JudgmentRules read_judgment(const json::Value& raw, const std::string& where = "document_judgment");

struct ChosenSpans {
    std::vector<std::pair<long long, long long>> spans;
    std::vector<std::string> omissions;  // max_chars | max_windows | scoring_omissions
};
// The best scored passages with some text around them, joined where they touch, within the limits.
ChosenSpans choose_spans(const json::Value& similarity, long long max_windows, long long max_chars, long long window_chars, long long padding_chars);

// The passages of a page as a ghimera.scored-native-context/1, from the page's last scoring row in the log.
// Throws AiError adapter_contract when the scores are not of this very text, page and question.
json::Value scored_passages(const KeptPage& page, const std::string& question, const StepRows& rows, const JudgmentRules& rules,
                            long long window_chars, bool second_look);

struct Disposition {
    std::string decision;   // accept, or hold for a second, wider look; after that nothing is held
    std::string relevance;  // the grade the page keeps, or empty
    std::string reason;
};
Disposition reading_disposition(const PageReading& reading, long long omitted_chars, bool second_look, double document_cosine, double keep_at_or_above);

}  // namespace ghn::ai
