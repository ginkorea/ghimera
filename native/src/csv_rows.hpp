#pragma once
#include <functional>
#include <string_view>
#include "json.hpp"
namespace ghn {
void each_csv_row(std::string_view text, const std::function<void(json::Value)>& accept, bool strict);
}
