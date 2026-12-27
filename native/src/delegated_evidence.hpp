#pragma once
#include <memory>
#include "delegation.hpp"
#include "evidence.hpp"

namespace ghn {
struct RawBody;
class State;
namespace delegation {
using Pages = std::vector<std::shared_ptr<const ai::KeptPage>>;
bool debit(State& state, const Value& request);
bool stage(State& state, const Value& request, const Value& item, const RawBody& raw, long long now);
Value usage(State& state, const Value& request);
Value assemble(State& state, const Value& request, const Value& receipt);
Pages verify(const Value& evidence, const std::string& run, const Value& question, const char* originals = nullptr);
Value summary(const Value& evidence);
}  // namespace delegation
}  // namespace ghn
