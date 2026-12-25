// The whole recipe of a research run (chimera.config/1, a TOML file): every section held to its shape, the
// sections held to each other, and what this program cannot do refused by name before anything is sent.
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "collect.hpp"
#include "graph_jobs.hpp"
#include "recall.hpp"
#include "rerank_run.hpp"
#include "run_journal.hpp"
#include "search.hpp"

namespace ghn::research {

using json::Array;
using json::Value;

struct Recipe {
    Value raw, record;  // as written, and whole, as the Python core's own record
    ai::CollectRules collect;
    ai::ModelBindings models;
    ai::ScoringRules scoring;
    graph::Recipe graph;
    std::optional<JournalPolicy> journal;
    std::optional<corpus::ReusePolicy> reuse;
    std::optional<corpus::ResearchReranking> reranking;

    const Value& research() const { return *record.find("research"); }
    const Value* section(const char* name) const;  // null when the recipe has none
    // A setting of [research_recovery], such as "query_control", or null.
    const Value* recovery(const char* name) const;
    std::pair<std::string, std::string> search_identity() const;  // of the engine, or of the strategy with several

    // Throws SpecError with the place of the setting.
    static Recipe read(const Value& raw);
    static Recipe of_record(const Value& record);  // from a run's own records
    static Recipe load(const std::string& path, long long max_bytes = 0);
};

// A question as a run is given it (ResearchRequest); throws SpecError when the recipe cannot take it.
Value read_request(const Recipe& recipe, const Value& raw);

}  // namespace ghn::research
