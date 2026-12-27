// A finished research run held against its own records.
#pragma once
#include <string>

#include "research_recipe.hpp"

namespace ghn::research {

// Everything in a research result follows from the pages and the log it carries: counts, scores, what the judge was
// shown, copies, names and relations, quotes and the answer are worked out again. Throws at the first thing that does not.
void check_result(const Value& result);
// Verify a relocated archive without opening a live source-work database or graph sink.
void check_retained(const std::string& run_id, const Value& request, const Value& result,
                    const std::string& journals, const std::string& originals);
// The same, and that it is the one that the run's sealed log, its kept originals and its graph tell of.
void check_against_records(const Recipe& recipe, const std::string& run_id, const Value& request, const Value& result);

}  // namespace ghn::research
