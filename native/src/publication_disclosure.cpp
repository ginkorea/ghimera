#include "publication_evidence.hpp"

#include <algorithm>
#include <set>

#include "rx.hpp"
#include "url.hpp"

namespace ghn::publication {
namespace {
bool sensitive(std::string name) {
    static const std::set<std::string> fields{"authorization",
                                              "proxyauthorization",
                                              "password",
                                              "cookie",
                                              "setcookie",
                                              "accesstoken",
                                              "refreshtoken",
                                              "apikey",
                                              "clientsecret",
                                              "privatekey",
                                              "xapikey",
                                              "xauthtoken",
                                              "xamzsecuritytoken",
                                              "secretaccesskey",
                                              "awssecretaccesskey",
                                              "configpath",
                                              "bindingspath",
                                              "localpath"};
    std::erase_if(name, [](char c) { return c == '-' || c == '_' || c == ' ' || c == '\t'; });
    return fields.contains(ascii_lower(name));
}

void check_text(const std::string& text, bool original) {
    static const Regex private_url(
        R"((?i)(?:https?://[^\s/?#]+@|file:/|)"
        R"([?&;](?:x-(?:amz|goog)-(?:signature|credential|security-token)|awsaccesskeyid|signature|sig|)"
        R"(access[_-]?token|refresh[_-]?token|token|api[_-]?key|key)=[^&\s]))",
        false, Regex::Input::bytes);
    static const Regex private_path(
        R"((?:\A|\s)(?:/(?:tmp|home|var/lib|etc|private|root|srv|proc|mnt|run/user)/|[A-Za-z]:\\|~/))");
    static const Regex credentials(
        R"((?im)(?:^\s{0,32}(?:proxy-authorization|authorization|set-cookie|cookie|x-api-key)[ \t]*:[ \t]*\S|)"
        R"~("(?:api[_-]?key|access[_-]?token|refresh[_-]?token|client[_-]?secret|)~"
        R"~(password|authorization|set-cookie|x-api-key)"\s*:\s*"[^"]|)~"
        R"(-----BEGIN (?:RSA |EC |OPENSSH )?PRIVATE KEY-----))",
        false, Regex::Input::bytes);
    auto inspect = [&](const std::string& value) {
        require(!private_url.search(value) && (original || !private_path.search(value)), "private_locator");
        require(!credentials.search(value), "private_field");
    };
    if (text.find_first_of(":/?&;%\\-") == text.npos) return;
    inspect(text);
    if (text.find('%') == text.npos) return;
    auto decoded = percent_decoded(text);
    if (decoded.size() == text.size()) return;
    inspect(decoded);
    if (decoded.find('%') != decoded.npos) {
        auto nested = percent_decoded(decoded);
        if (nested.size() != decoded.size()) inspect(nested);
    }
}
}  // namespace

void check_disclosure(const json::Value& value) {
    if (value.is_string()) {
        check_text(value.as_string(), false);
    } else if (value.is_array()) {
        for (const auto& member : value.as_array())
            check_disclosure(member);
    } else if (value.is_object()) {
        require(!value.has("value") || !sensitive(value.str("name")), "private_field");
        for (const auto& [name, member] : value.members()) {
            require(!sensitive(name), "private_field");
            if (name == "headers" && member.is_array()) {
                for (const auto& entry : member.as_array()) {
                    if (entry.is_array() && entry.size() == 2 && entry.as_array().front().is_string())
                        require(!sensitive(entry.as_array().front().as_string()), "private_field");
                }
            }
            check_disclosure(member);
        }
    }
}

// A grant is still required for the entire original. Match known accidental
// disclosures across read boundaries without buffering or changing its bytes.
void OriginalDisclosure::accept(std::string_view bytes) {
    constexpr size_t block = 65536, overlap = 2048;
    while (!bytes.empty()) {
        const auto chunk = bytes.substr(0, block);
        tail_.append(chunk);
        check_text(tail_, true);
        if (tail_.size() > overlap) tail_.erase(0, tail_.size() - overlap);
        bytes.remove_prefix(chunk.size());
    }
}

}  // namespace ghn::publication
