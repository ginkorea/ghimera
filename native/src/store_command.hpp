// ghimera-native store: what a person does with the store of kept pages.
#pragma once
#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

#include "recall.hpp"

namespace ghn::corpus {

// The client for an encoder server, as [encoder] and [query_encoder] describe it.
std::shared_ptr<Encoder> connect_encoder(const EmbeddingService& service, ServiceWire* other = nullptr);  // `other` in place of the network
std::shared_ptr<Encoder> connected(const EmbeddingService& service);  // the same, as an EncoderMaker
std::shared_ptr<Library> open_library(const std::string& path);

//  ends an add between two encoder calls, so that none is left without a known outcome.
int store_command(const std::vector<std::string>& args, std::ostream& out, const std::function<bool()>& stopped = {}, const EncoderMaker& make = connected);

}  // namespace ghn::corpus
