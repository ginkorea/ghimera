#pragma once
#include <set>
#include "runner_pages.hpp"

namespace ghn::ai {
void validate_reader(const Site&, const json::Value& raw, const std::string& where);
void install_reader(RunnerPages::Settings&, const json::Value& profile, const json::Value& recipe);
const Seed* seed_at(const Site&, const std::string& url);
bool stopped(const Site&, const std::string& url);
void select_leads(const Site&, KeptPage&, const std::set<std::string>& navigation_links = {});
using ApiProgress = std::function<bool(const json::Array&)>;
bool read_rows(const Site&, const RunnerPages::Settings&, const std::string& type, KeptPage&,
               const ApiProgress& progress = {});
}  // namespace ghn::ai
