// How each page of a finished run was come by, held to the recipe and to the run's own log: routes, sessions, the two
// browsers, kept originals, feeds, the owner's files, and what models read of scans and pictures.
#pragma once
#include <memory>
#include <vector>

#include "evidence.hpp"
#include "run_steps.hpp"

namespace ghn::ai {

// `config`: the run's whole recipe. Throws std::exception naming what does not hold.
void check_sources(const json::Value& config, const StepRows& rows, const std::vector<std::shared_ptr<const KeptPage>>& pages, const json::Value* graph);

}  // namespace ghn::ai
