#pragma once

#include "publication_io.hpp"

namespace ghn::publication {

// The local feed receipt supplies the batch and published binding keys. Read the
// item stream to recover its exact closure before admitting it for export.
void inventory(Manifest&, const json::Value& key, const Locate&, bool stage = true);
void verify_metadata_source(const Manifest&, const Locate&);
void project_metadata(Manifest&, const Member& input, const Locate&, bool stage);

struct Counts {
    long long records = 0, originals = 0, media = 0, bindings = 0, citations = 0, relationships = 0;
};
Counts verify_metadata(const Manifest&, const Locate&);
Counts verify_research(const Manifest&, const Locate&);
Counts verify(const Manifest&, const Locate&);
void check_disclosure(const json::Value&);

class OriginalDisclosure {
public:
    void accept(std::string_view bytes);

private:
    std::string tail_;
};

Locate published(const std::filesystem::path& stream);
using VerifiedManifest = std::function<void(const Manifest&, const std::string&, const Counts&)>;
json::Value verify_stream(const std::filesystem::path& stream, long long after, long long through,
                          const std::string& anchor = {}, const VerifiedManifest& visit = {});
}  // namespace ghn::publication
