#include "credentials.hpp"

#include "api.hpp"
#include "rx.hpp"
#include "strict.hpp"

namespace ghn {

namespace {

CredentialBindings& bound() {
    static CredentialBindings bindings;
    return bindings;
}

std::string variable_name(strict::Model& m, const std::string& key) {
    auto name = m.str(key, "", true);
    static const Regex valid(R"(\A[A-Za-z_][A-Za-z0-9_]*\z)");
    if (!valid.search(name)) strict::refuse(m.where() + "." + key, "names the environment variable that holds the value, never the value");
    return name;
}

template <class Read>
void each(strict::Model& m, const std::string& key, Read&& read) {
    const auto* rows = m.get(key);
    if (!rows) return;
    if (!rows->is_array()) strict::refuse(m.where() + "." + key, "is a list");
    for (size_t i = 0; i < rows->size(); ++i) {
        strict::Model row(rows->as_array()[i], m.where() + "." + key + "[" + std::to_string(i) + "]");
        read(row);
        row.finish();
    }
}

}  // namespace

CredentialBindings read_credentials(const json::Value& raw) {
    strict::Model m(raw, "credentials");
    CredentialBindings bindings;
    m.literal("schema", "", {"chimera.command-credentials/1"}, true);
    each(m, "completions", [&](strict::Model& row) {
        const auto endpoint = row.str("endpoint", "", true);
        if (endpoint.empty() || !bindings.completions.emplace(endpoint, variable_name(row, "environment_variable")).second)
            strict::refuse(row.where() + ".endpoint", "is empty or repeats");
    });
    if (const auto* encoder = m.get("encoder_environment_variable"); encoder && !encoder->is_null()) bindings.encoder = variable_name(m, "encoder_environment_variable");
    each(m, "sources", [&](strict::Model& row) {
        const auto session = row.str("session_id", "", true);
        auto& headers = bindings.sources[session];
        if (session.empty() || !headers.empty()) strict::refuse(row.where() + ".session_id", "is empty or repeats");
        each(row, "headers", [&](strict::Model& header) {
            const auto name = header.str("name", "", true);
            for (const auto& [other, ignored] : headers)
                if (name.empty() || other == name) strict::refuse(header.where() + ".name", "is empty or repeats");
            headers.emplace_back(name, variable_name(header, "environment_variable"));
        });
        if (headers.empty()) strict::refuse(row.where() + ".headers", "names at least one header");
    });
    m.finish();
    return bindings;
}

CredentialBindings load_credentials(const std::string& path) { return read_credentials(json::parse(read_file(path))); }

std::string CredentialBindings::variable(const std::string& endpoint, bool of_encoder) const {
    if (of_encoder) return encoder;
    const auto found = completions.find(endpoint);
    return found == completions.end() ? "" : found->second;
}

void CredentialBindings::check() const {
    const auto held = [](const std::string& name) {
        if (const auto secret = read_api_secret(name); !secret || secret->empty())
            throw std::runtime_error("the environment variable " + name + ", named in the credentials file, is not set or does not fit a header");
    };
    for (const auto& [endpoint, name] : completions) held(name);
    if (!encoder.empty()) held(encoder);
    for (const auto& [session, headers] : sources)
        for (const auto& [header, name] : headers) held(name);
}

void bind_credentials(CredentialBindings bindings) { bound() = std::move(bindings); }
const CredentialBindings& bound_credentials() { return bound(); }

}  // namespace ghn
