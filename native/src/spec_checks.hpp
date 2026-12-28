#pragma once

#include <string>
#include <vector>

namespace ghn {
class Regex;
const Regex& id_pattern();
void check_patterns(const std::vector<std::string>& values, const std::string& where);
void check_selectors(const std::vector<std::string>& values, const std::string& where);
void check_zone(const std::string& zone, const std::string& where);
}  // namespace ghn
