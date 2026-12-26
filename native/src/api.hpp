#pragma once

#include <optional>

#include "spec.hpp"
#include "state.hpp"

namespace ghn {

std::optional<std::string> read_api_secret(const std::string& binding);
std::string api_url(const Seed& seed, const std::string& cursor);
std::string api_cursor_url(const std::string& endpoint, const std::string& parameter, const std::string& cursor,
                           bool replace = false);
bool reserve_api_units(State& state, const ApiRecipe& api, double now, const std::function<bool()>& debit = {});
bool hold_exhausted_api(State& state, const ApiRecipe& api, int status, const std::string& response, double now);
bool api_cursor_expired(const ApiRecipe& api, int status, const std::string& response);

}  // namespace ghn
