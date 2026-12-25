// PDF and Word files from this machine's own disk ([local_inputs], ghimera.local-inputs/1): only files
// under the folders the recipe allows, never through a link, and only the exact bytes that were named by
// SHA-256 (port of ghimera.local_inputs).
#pragma once
#include <string>
#include <vector>

#include "json.hpp"

namespace ghn {

struct LocalDocument {
    std::string path, sha256, content_type;
    std::string address() const { return "urn:ghimera:local:" + sha256; }  // stands for the file; its path is never kept
};
// A list of tables with path, sha256 and content_type; throws SpecError.
std::vector<LocalDocument> read_local_documents(const json::Value& list, const std::string& where);

class LocalInputs {
public:
    explicit LocalInputs(const json::Value& raw);  // throws SpecError
    bool permits(const std::string& path) const;
    struct Snapshot { std::string bytes; json::Value evidence; };  // ghimera.local-input-evidence/1
    Snapshot read(const LocalDocument& document) const;            // throws GhimeraRefused

private:
    json::Value policy_;
};

}  // namespace ghn
