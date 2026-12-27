// Secrets by the name of the environment variable that holds them (--credentials FILE,
// chimera.command-credentials/1), kept apart from recipes. The file holds names only, a value is
// read when it is sent, and no value reaches an error, a receipt or a log.
#pragma once
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"

namespace ghn {

struct CredentialBindings {
    std::map<std::string, std::string> completions;  // endpoint -> variable
    std::string encoder;                             // variable, or none
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> sources;  // session id -> header name and variable

    std::string variable(const std::string& endpoint, bool of_encoder = false) const;  // empty when none is bound
    void check() const;  // every variable named is set and fits a header; throws std::runtime_error naming the one that does not
};

CredentialBindings read_credentials(const json::Value& raw);
CredentialBindings load_credentials(const std::string& path);

// Makes the file's names known to every service the program reaches: one that asks for a credential
// and names none of its own takes the one bound to its endpoint.
void bind_credentials(CredentialBindings bindings);
const CredentialBindings& bound_credentials();

// Offline commands reconstruct policy records from variable names alone.
// Use before starting threads, never to swap credentials in a running service.
class OfflineBindings {
public:
    explicit OfflineBindings(CredentialBindings names) : prior_(bound_credentials()) {
        bind_credentials(std::move(names));
    }
    ~OfflineBindings() { bind_credentials(std::move(prior_)); }
    OfflineBindings(const OfflineBindings&) = delete;
    OfflineBindings& operator=(const OfflineBindings&) = delete;

private:
    CredentialBindings prior_;
};

}  // namespace ghn
