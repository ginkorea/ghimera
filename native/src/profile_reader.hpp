#pragma once
#include <set>
#include "runner_pages.hpp"

namespace ghn::ai {
void validate_reader(const Site&, const json::Value& raw, const std::string& where);
void install_reader(RunnerPages::Settings&, const json::Value& profile, const json::Value& recipe);
const Seed* seed_at(const Site&, const std::string& url);
bool stopped(const Site&, const std::string& url);
void select_leads(const Site&, KeptPage&, const std::set<std::string>& navigation_links = {});
bool read_rows(const Site&, const RunnerPages::Settings&, const std::string& type, KeptPage&);
}  // namespace ghn::ai
