#include "publication_manifest.hpp"

#include <algorithm>
#include <set>
#include <utility>

#include "record_json.hpp"
#include "rx.hpp"

namespace ghn::publication {
using ai::fields;
using json::Value;

void require(bool ok, const char* code) {
    if (!ok) throw Refusal(code);
}

bool digest(const std::string& text) {
    return text.size() == 64 && text.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool identifier(const std::string& text) {
    static const Regex pattern(R"(\A[A-Za-z0-9][A-Za-z0-9._-]{0,127}\z)");
    return pattern.search(text) && text.find("..") == std::string::npos;
}

bool relative_key(const std::string& key) {
    static const Regex pattern(R"(\A[A-Za-z0-9._~-]{1,255}(?:/[A-Za-z0-9._~-]{1,255})*\z)");
    return key.size() <= 1024 && pattern.search(key) && key.find("..") == std::string::npos &&
           ("/" + key + "/").find("/./") == std::string::npos;
}

void unique_fields(const Value& value) {
    if (value.is_object()) {
        std::set<std::string_view> names;
        for (const auto& [name, member] : value.members()) {
            require(names.insert(name).second, "duplicate_field");
            unique_fields(member);
        }
    } else if (value.is_array()) {
        for (const auto& element : value.as_array())
            unique_fields(element);
    }
}

std::string object_key(const std::string& sha256) {
    require(digest(sha256), "invalid_digest");
    return "objects/" + sha256.substr(0, 2) + "/" + sha256;
}

std::string completion_key(long long sequence) {
    require(sequence > 0, "invalid_sequence");
    const auto digits = std::to_string(sequence);
    return "complete/" + std::string(20 - digits.size(), '0') + digits + ".json";
}

namespace {
const Value& required(const Value& object, const char* name) {
    const auto* result = object.find(name);
    require(result, "incomplete_manifest");
    return *result;
}

Value content(const Manifest& m) {
    static const std::set<std::string> modes{"standing", "request", "mission", "research"};
    static const Regex item_format(R"(\A[a-z][a-z0-9-]{0,40}\.external-item/2\z)");
    static const Regex source_name(R"(\A[a-z][a-z0-9_]{0,40}\z)");
    const auto& grant = m.approval;
    require(identifier(m.producer) && identifier(m.destination) && digest(m.installation_sha256) &&
                modes.contains(m.mode) && source_name.search(m.source) && identifier(m.subject) && digest(m.revision),
            "invalid_scope");
    require(identifier(grant.id) && digest(grant.sha256) && parse_instant(grant.expires_at) &&
                (grant.originals == "required" || grant.originals == "available" || grant.originals == "digest" ||
                 grant.originals == "metadata"),
            "invalid_approval");
    const auto result = m.mode == "research";
    require(!result || m.source == "research", "invalid_scope");
    require(m.mode != "request" || (m.subject.starts_with("req-") && m.subject.size() > 4), "invalid_scope");
    const auto metadata = grant.originals == "metadata";
    if (metadata) {
        require(!result && !grant.media && !grant.protected_data && m.format == "ghimera.publication-metadata/1" &&
                    digest(m.source_batch_sha256) && m.objects.size() == 1,
                "invalid_metadata_grant");
    } else
        require(m.source_batch_sha256.empty() && (result ? m.format == "ghimera.research-evidence/1" &&
                                                               grant.protected_data && grant.originals == "required"
                                                         : item_format.search(m.format).has_value()),
                "unsupported_payload");
    require(m.records > 0 && m.records <= (result ? 1 : 100000) && !m.objects.empty() && m.objects.size() <= 16384,
            "invalid_inventory");
    auto objects = Value::array();
    std::set<std::string> names;
    for (const auto& part : m.objects) {
        const auto& role = part.role;
        if (objects.size() == 0) {
            require(role == (result ? "result" : metadata ? "metadata" : "items"), "missing_payload");
        } else if (role == "raw" || role == "original") {
            require(grant.originals != "digest", "original_disclosure_denied");
        } else if (role == "media" || role == "bindings") {
            require(grant.media, "media_disclosure_denied");
        } else {
            throw Refusal("unsupported_member");
        }
        require(relative_key(part.name) && names.insert(part.name).second && digest(part.sha256) && part.bytes >= 0 &&
                    part.bytes <= max_object,
                "invalid_member");
        auto entry = fields({{"role", role},
                             {"name", part.name},
                             {"key", object_key(part.sha256)},
                             {"sha256", part.sha256},
                             {"bytes", part.bytes}});
        if (role == "raw" || role == "result") {
            require(digest(part.original_sha256) && part.original_bytes >= 0 && part.original_bytes <= max_expanded,
                    "invalid_original");
            entry.set("original_sha256", part.original_sha256);
            entry.set("original_bytes", part.original_bytes);
        } else {
            require(part.original_sha256.empty() && !part.original_bytes, "unexpected_original");
        }
        objects.push(std::move(entry));
    }
    auto approval = fields({{"id", grant.id},
                            {"sha256", grant.sha256},
                            {"expires_at", grant.expires_at},
                            {"originals", grant.originals},
                            {"media", grant.media},
                            {"protected_data", grant.protected_data}});
    auto body = fields({{"schema", "ghimera.publication/1"},
                        {"producer", m.producer},
                        {"installation_sha256", m.installation_sha256},
                        {"destination", m.destination},
                        {"mode", m.mode},
                        {"source", m.source},
                        {"subject", m.subject},
                        {"revision", m.revision},
                        {"approval", std::move(approval)},
                        {"format", m.format},
                        {"records", m.records},
                        {"objects", std::move(objects)}});
    if (metadata) body.set("source_batch_sha256", m.source_batch_sha256);
    return body;
}
}  // namespace

std::string Manifest::owner() const {
    require(identifier(producer) && identifier(destination) && digest(installation_sha256), "invalid_owner");
    return ai::sorted_json(fields({{"schema", "ghimera.producer/1"},
                                   {"producer", producer},
                                   {"destination", destination},
                                   {"installation_sha256", installation_sha256}})) +
           "\n";
}

std::string Manifest::id() const {
    return ai::content_digest_of(content(*this));
}

std::string Manifest::bytes() const {
    require(sequence > 0, "invalid_sequence");
    auto body = content(*this);
    body.set("delivery_id", ai::content_digest_of(body));
    body.set("sequence", sequence);
    require(sequence == 1 ? previous_manifest_sha256.empty() : digest(previous_manifest_sha256), "invalid_chain");
    if (sequence > 1) body.set("previous_manifest_sha256", previous_manifest_sha256);
    auto bytes = ai::sorted_json(body) + "\n";
    require(bytes.size() <= max_manifest, "manifest_too_large");
    return bytes;
}

long long Manifest::transferred() const {
    long long sum = 0;
    for (const auto& part : objects)
        sum += part.bytes;
    return sum;
}

Manifest Manifest::parse(const std::string& bytes) {
    require(bytes.size() <= max_manifest, "manifest_too_large");
    const auto body = json::parse(bytes);
    unique_fields(body);
    require(body.str("schema") == "ghimera.publication/1", "unsupported_manifest");
    Manifest m;
    m.producer = body.str("producer");
    m.installation_sha256 = body.str("installation_sha256");
    m.previous_manifest_sha256 = body.str("previous_manifest_sha256");
    m.destination = body.str("destination");
    m.mode = body.str("mode");
    m.source = body.str("source");
    m.subject = body.str("subject");
    m.revision = body.str("revision");
    const auto& grant = required(body, "approval");
    m.approval = {grant.str("id"),
                  grant.str("sha256"),
                  grant.str("expires_at"),
                  grant.str("originals"),
                  required(grant, "media").as_bool(),
                  required(grant, "protected_data").as_bool()};
    m.format = body.str("format");
    m.source_batch_sha256 = body.str("source_batch_sha256");
    m.records = body.integer("records");
    m.sequence = body.integer("sequence");
    for (const auto& o : required(body, "objects").as_array()) {
        m.objects.push_back({o.str("role"), o.str("name"), o.str("sha256"), required(o, "bytes").as_int(),
                             o.str("original_sha256"), o.integer("original_bytes")});
    }
    // Reconstruct the contract to check the ID, all derived object keys, types and unknown fields together.
    require(m.bytes() == bytes, "manifest_mismatch");
    return m;
}
}  // namespace ghn::publication
