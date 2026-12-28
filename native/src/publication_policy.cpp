#include "publication_policy.hpp"

#include <algorithm>
#include <openssl/rand.h>
#include <unistd.h>

#include "private_store.hpp"
#include "publication_codec.hpp"
#include "record_json.hpp"
#include "rx.hpp"
#include "strict.hpp"
#include "url.hpp"

namespace ghn::publication {
namespace fs = std::filesystem;
using ai::fields;
using json::Value;

namespace {
constexpr auto identity_file = ".ghimera-producer";
constexpr auto approval_file = ".ghimera-grants";
constexpr auto volume_file = ".ghimera-recipient";

fs::path root(const std::string& text) {
    fs::path path(text);
    require(text.find('\0') == std::string::npos && path.is_absolute() && path.lexically_normal() == path &&
                !path.filename().empty() && path != path.root_path(),
            "invalid_storage_root");
    return path;
}

bool inside(const fs::path& child, const fs::path& base) {
    if (base.empty()) return false;
    auto path = child.lexically_relative(base);
    return !path.empty() && *path.begin() != "..";
}

std::string nonce() {
    std::string random(32, '\0');
    require(RAND_bytes(reinterpret_cast<unsigned char*>(random.data()), random.size()) == 1, "identity_unavailable");
    return sha256_hex(random);
}

void private_root(const fs::path& directory) {
    refuse_symlinks(directory);
    check_private_directory(directory);
}

std::string marker(const fs::path& directory, bool provision = false) {
    private_root(directory);
    auto file = directory / volume_file;
    if (provision && !fs::exists(file)) create_exclusive(file, nonce());
    auto id = read_private_file(file, 64);
    require(digest(id), "recipient_volume_mismatch");
    return id;
}

Value destination_record(const Destination& d) {
    // Local names stay private. Moving a recipient or a bucket needs explicit review.
    return fields({{"id", d.id},
                   {"prefix", d.prefix},
                   {"directory", d.directory},
                   {"bucket", d.bucket},
                   {"region", d.region},
                   {"endpoint", d.endpoint}});
}

Destination read_target(const Value& row, Limits& limits) {
    strict::Model t(row, "destination");
    Destination d{t.str("id", "", true), t.str("prefix", ""), t.str("directory", ""),
                  t.str("bucket", ""),   t.str("region", ""), t.str("endpoint", "")};
    const auto count = t.integer("max_pending", limits.deliveries, 1, limits.deliveries);
    const auto bytes = t.integer("max_bytes", limits.bytes, 1, limits.bytes);
    t.finish();
    if (count < limits.deliveries || bytes < limits.bytes) limits.destinations.emplace(d.id, QueueSize{count, bytes});
    require(identifier(d.id) && (d.prefix.empty() || (d.prefix.ends_with('/') && relative_key(d.prefix + "object") &&
                                                      d.prefix.size() <= 500)),
            "invalid_destination");
    if (!d.directory.empty()) {
        root(d.directory);
        require(d.bucket.empty() && d.endpoint.empty() && d.region.empty(), "ambiguous_destination");
    } else {
        static const Regex bucket(R"(\A[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]\z)");
        static const Regex region(R"(\A[a-z0-9-]{1,64}\z)");
        require(bucket.search(d.bucket) && d.bucket.find("..") == std::string::npos && region.search(d.region),
                "invalid_bucket");
        if (!d.endpoint.empty()) {
            const auto u = url_split(d.endpoint);
            static const Regex host(R"(\A[A-Za-z0-9.-]+(?::[0-9]{1,5})?\z)");
            require(host.search(u.netloc) && d.endpoint == u.scheme + "://" + u.netloc &&
                        (u.scheme == "https" || (u.scheme == "http" && u.hostname() == "127.0.0.1")),
                    "unsafe_endpoint");
        }
    }
    return d;
}

Manifest read_grant(const Policy& p, const Value& raw) {
    strict::Model g(raw, "grant");
    Manifest m;
    m.producer = p.producer;
    m.mode = g.literal("mode", "", {"standing", "request", "mission", "research"}, true);
    m.destination = g.str("destination", "", true);
    m.source = g.str("source", "", true);
    m.subject = g.str("subject", "");
    m.revision = g.str("revision", "", true);
    m.approval.id = g.str("id", "", true);
    m.approval.expires_at = g.str("expires_at", "", true);
    m.approval.originals = g.literal("originals", "", {"required", "available", "digest", "metadata"}, true);
    m.approval.media = g.boolean("media", false);
    m.approval.protected_data = g.boolean("protected_data", false);
    g.finish();
    if (m.approval.originals == "metadata")
        require(!m.approval.media && !m.approval.protected_data, "invalid_metadata_grant");
    static const Regex source(R"(\A[a-z][a-z0-9_]{0,40}\z)");
    require(p.destinations.contains(m.destination) && source.search(m.source) && identifier(m.approval.id) &&
                digest(m.revision) && parse_instant(m.approval.expires_at),
            "invalid_grant");
    require(identifier(m.subject) || (m.subject.empty() && (m.mode == "mission" || m.mode == "research")),
            "missing_subject");
    if (m.mode == "request") require(m.subject.starts_with("req-") && m.subject.size() > 4, "missing_request");
    if (m.mode == "research") {
        require(!p.research.empty() && m.source == "research", "missing_research_store");
        require(m.approval.protected_data && m.approval.originals == "required", "research_disclosure_required");
    }
    m.approval.sha256 =
        ai::content_digest_of(fields({{"producer", m.producer},
                                      {"grant", g.out()},
                                      {"target", destination_record(p.destinations.at(m.destination))}}));
    return m;
}

std::string identity(const Policy& p) {
    private_root(p.state);
    private_root(p.out);
    const auto data = read_private_file(p.state / identity_file, 1024);
    const auto id = json::parse(data);
    require(id.str("producer") == p.producer && digest(id.str("installation")) &&
                read_private_file(p.out / identity_file, 1024) == data,
            "producer_volume_mismatch");
    return id.str("installation");
}

ArchivePolicy read_archive(const Value& raw, const Policy& p) {
    strict::Model config(raw, "archive");
    ArchivePolicy a;
    a.encoding = config.literal("encoding", "", {"jsonl-zstd", "parquet-zstd"}, true);
    require(archive_supported(a.encoding), "archive_codec_unavailable");
    a.input = config.literal("input", "recipient", {"recipient", "direct"});
    a.automatic = config.boolean("automatic", false);
    a.max_entries = config.integer("max_entries", 64, 1, archive_max_entries);
    a.max_rows = config.integer("max_rows", 16384, 1, archive_max_rows);
    a.max_file_bytes = config.integer("max_file_bytes", archive_max_bytes, 4096, archive_max_bytes);
    a.max_read_bytes = config.integer("max_read_bytes", 256LL << 20, 4096, 1LL << 44);
    a.max_seconds = config.integer("max_seconds", 300, 1, 86400);
    a.flush_seconds = config.integer("flush_seconds", 30, 0, 86400);
    const auto* grants = config.get("grants");
    require(grants && grants->is_array() && grants->size() && grants->size() <= p.grants.size(), "archive_grants");
    for (const auto& grant : grants->as_array()) {
        require(grant.is_string() && a.grants.insert(grant.as_string()).second, "archive_grants");
        const auto it = std::find_if(p.grants.begin(), p.grants.end(),
                                     [&](const Manifest& m) { return m.approval.id == grant.as_string(); });
        require(it != p.grants.end(), "archive_grants");
    }
    if (const auto* raw_retire = config.get("retire")) {
        strict::Model settings(*raw_retire, "retire");
        auto& r = a.retire.emplace();
        r.automatic = settings.boolean("automatic", false);
        r.min_age_seconds = settings.integer("min_age_seconds", 604800, 0, 315576000);
        r.max_scan_files = settings.integer("max_scan_files", 10000, 1, 1000000);
        r.max_scan_bytes = settings.integer("max_scan_bytes", 256LL << 20, 4096, 1LL << 40);
        const auto* selected = settings.get("grants");
        require(selected && selected->is_array() && selected->size() && selected->size() <= a.grants.size(),
                "retirement_grants");
        for (const auto& grant : selected->as_array()) {
            require(grant.is_string() && a.grants.contains(grant.as_string()) &&
                        r.grants.insert(grant.as_string()).second,
                    "retirement_grants");
            const auto it = std::find_if(p.grants.begin(), p.grants.end(),
                                         [&](const auto& m) { return m.approval.id == grant.as_string(); });
            require((it->mode == "standing" || it->mode == "request") && it->approval.originals == "required" &&
                        !it->approval.protected_data,
                    "retirement_replay_required");
        }
        if (const auto* holds = settings.get("holds")) {
            require(holds->is_array() && holds->size() <= 4096, "invalid_archive_hold");
            for (const auto& hold : holds->as_array())
                require(hold.is_string() && digest(hold.as_string()) && r.holds.insert(hold.as_string()).second,
                        "invalid_archive_hold");
        }
        settings.finish();
    }
    config.finish();
    return a;
}

Value decisions(const Policy& p, bool inspect_targets) {
    auto entries = Value::object();
    for (const auto& m : p.grants)
        entries.set(m.approval.id, m.approval.sha256);
    auto review = fields({{"schema", "ghimera.publication-review/1"},
                          {"producer", p.producer},
                          {"installation", identity(p)},
                          {"grants", entries}});
    if (const auto& r = p.retention)
        review.set("retention", fields({{"min_age_seconds", r->min_age_seconds},
                                        {"max_entries", r->max_entries},
                                        {"max_bytes", r->max_bytes}}));
    if (p.archive) review.set("archive", p.archive->review());
    if (!p.volumes.empty()) {
        auto limits = Value::array();
        for (const auto& volume : p.volumes)
            limits.push(volume.review());
        review.set("storage", std::move(limits));
    }
    if (inspect_targets) {
        auto recipients = Value::object();
        for (const auto& [id, d] : p.destinations) {
            if (!d.directory.empty()) recipients.set(id, marker(d.directory));
        }
        review.set("volumes", recipients);
    }
    return review;
}

Value active(const Policy& policy, const Manifest* grant = nullptr) {
    const auto expected = decisions(policy, false);
    const auto proof = json::parse(read_private_file(policy.state / approval_file, 1 << 20));
    unique_fields(proof);
    auto scope = proof;
    require(scope.erase("volumes") && proof.find("volumes")->is_object(), "invalid_review");
    if (!grant) {
        require(scope == expected, "approval_changed");
    } else {
        // Independent routes remain deliverable while a changed grant is awaiting approval.
        require(scope.str("schema") == expected.str("schema") && scope.str("producer") == policy.producer &&
                    scope.str("installation") == expected.str("installation") && scope.find("grants") &&
                    scope.find("grants")->str(grant->approval.id) == grant->approval.sha256,
                "approval_changed");
    }
    return proof;
}

void check_actor(const Policy& p, const Manifest& m) {
    const auto* target = p.destinations.contains(m.destination) ? &p.destinations.at(m.destination) : nullptr;
    require(target && p.producer == m.producer, "recipient_mismatch");
    const auto selected = p.select(m.mode, m.source, m.subject, m.revision);
    require(selected && selected->destination == m.destination &&
                selected->installation_sha256 == m.installation_sha256 &&
                selected->approval.sha256 == m.approval.sha256 && selected->approval.id == m.approval.id &&
                selected->approval.media == m.approval.media &&
                selected->approval.protected_data == m.approval.protected_data &&
                selected->approval.originals == m.approval.originals &&
                selected->approval.expires_at == m.approval.expires_at,
            "approval_changed");
}
}  // namespace

Value ArchivePolicy::review() const {
    auto selected = Value::array();
    for (const auto& id : grants)
        selected.push(id);
    auto result = fields({{"encoding", encoding},
                          {"grants", std::move(selected)},
                          {"input", input},
                          {"automatic", automatic},
                          {"flush_seconds", flush_seconds},
                          {"max_seconds", max_seconds},
                          {"max_rows", max_rows},
                          {"max_entries", max_entries},
                          {"max_file_bytes", max_file_bytes},
                          {"max_read_bytes", max_read_bytes}});
    if (retire) {
        const auto& r = *retire;
        result.set("retire", fields({{"automatic", r.automatic},
                                     {"min_age_seconds", r.min_age_seconds},
                                     {"max_scan_files", r.max_scan_files},
                                     {"max_scan_bytes", r.max_scan_bytes},
                                     {"holds", ai::strings({r.holds.begin(), r.holds.end()})},
                                     {"grants", ai::strings({r.grants.begin(), r.grants.end()})}}));
    }
    return result;
}

std::string Destination::fingerprint() const {
    return ai::content_digest_of(destination_record(*this));
}

std::string Destination::stream(const std::string& producer) const {
    return prefix + "portable/v1/" + producer + "/" + id + "/";
}

QueueSize Limits::capacity(const std::string& destination) const {
    const auto target = destinations.find(destination);
    return target == destinations.end() ? QueueSize{deliveries, bytes} : target->second;
}

Policy Policy::load(const fs::path& path) {
    Policy p;
    p.path = fs::absolute(path);
    refuse_symlinks(p.path);
    const auto source = read_private_file(p.path, 1 << 20);
    p.source_hash_ = sha256_hex(source);
    const auto raw = json::parse(source);
    unique_fields(raw);
    strict::Model config(raw, "publication");
    config.literal("schema", "", {"ghimera.publication-config/1"}, true);
    p.producer = config.str("producer", "", true);
    p.state = root(config.str("state", "", true));
    p.out = root(config.str("out", "", true));
    if (auto s = config.str("originals", ""); !s.empty()) p.originals = root(s);
    if (auto s = config.str("research", ""); !s.empty()) p.research = root(s);
    require(identifier(p.producer) && !inside(p.state, p.out), "invalid_installation");
    p.limits = {config.integer("max_pending", 256, 1, 100000),
                config.integer("max_bytes", 1LL << 30, 1, 1LL << 44),
                config.integer("retry_seconds", 30, 1, 86400),
                config.integer("poll_seconds", 5, 1, 3600),
                config.integer("directory_workers", 1, 1, 4),
                config.boolean("wake_on_write", false),
                {}};
    if (const auto* raw_policy = config.get("retention")) {
        strict::Model policy(*raw_policy, "retention");
        auto& retention = p.retention.emplace();
        retention.min_age_seconds = policy.integer("min_age_seconds", retention.min_age_seconds, 0, 315576000);
        retention.max_entries = policy.integer("max_entries", retention.max_entries, 1, 512);
        retention.max_bytes = policy.integer("max_bytes", retention.max_bytes, 1, 1LL << 40);
        policy.finish();
    }
    const auto* archive = config.get("archive");
    const auto* volumes = config.get("volumes");
    const auto* targets = config.get("destinations");
    const auto* grants = config.get("grants");
    config.finish();
    require(targets && targets->is_array() && targets->size() && targets->size() <= 128 && grants &&
                grants->is_array() && grants->size() <= 1024,
            "invalid_routes");
    for (const auto& row : targets->as_array()) {
        const auto d = read_target(row, p.limits);
        require(!d.directory.empty() || p.limits.directory_workers == 1, "directory_workers_require_directory");
        if (!d.directory.empty()) {
            for (const auto& dir : {p.state, p.out, p.originals, p.research})
                if (!dir.empty())
                    require(!inside(d.directory, dir) && !inside(dir, d.directory), "recipient_overlaps_producer");
        }
        require(p.destinations.emplace(d.id, d).second, "duplicate_destination");
    }
    std::set<std::string> ids;
    for (const auto& raw_grant : grants->as_array()) {
        auto grant = read_grant(p, raw_grant);
        require(ids.insert(grant.approval.id).second, "duplicate_approval");
        for (const auto& earlier : p.grants)
            if (earlier.mode == grant.mode && earlier.source == grant.source && earlier.revision == grant.revision)
                require(!grant.subject.empty() && !earlier.subject.empty() && grant.subject != earlier.subject,
                        "ambiguous_grant");
        p.grants.push_back(std::move(grant));
    }
    if (archive) p.archive = read_archive(*archive, p);
    if (volumes) p.configure_volumes(*volumes);
    return p;
}

Value Policy::prepare() const {
    private_root(state);
    private_root(out);
    const auto pin = state / identity_file;
    if (!fs::exists(pin)) {
        require(!fs::exists(state / approval_file) && !fs::exists(out / identity_file), "producer_volume_mismatch");
        write_private_file_once(pin, ai::sorted_json(fields({{"producer", producer}, {"installation", nonce()}})));
    }
    if (!fs::exists(out / identity_file)) {
        require(!fs::exists(state / approval_file), "producer_volume_mismatch");
        write_private_file_once(out / identity_file, read_private_file(pin, 1024));
    }
    identity(*this);
    if (!research.empty()) {
        private_root(research);
        if (!fs::exists(research / identity_file))
            write_private_file_once(research / identity_file, read_private_file(pin, 1024));
        check_research();
    }
    if (!originals.empty()) private_root(originals);
    for (const auto& [_, d] : destinations)
        if (!d.directory.empty()) marker(d.directory, true);
    return review();
}

Value Policy::review() const {
    auto report = decisions(*this, true);
    report.set("review_sha256", ai::content_digest_of(report));
    return report;
}

void Policy::approve(const std::string& review_sha256) const {
    const auto proof = decisions(*this, true);
    require(ai::content_digest_of(proof) == review_sha256, "stale_review");
    for (const auto& m : grants)
        require(*parse_instant(m.approval.expires_at) > now_seconds(), "grant_expired");
    write_file_atomic(state / approval_file, json::dump(proof));
    sync_directory(state);
}

std::string Policy::installation() const {
    return identity(*this);
}

void Policy::check_storage() const {
    identity(*this);
    require(!::access(state.c_str(), W_OK) && !::access(out.c_str(), W_OK), "read_only_volume");
}

void Policy::check_research(bool read_only) const {
    require(!research.empty(), "missing_research_store");
    private_root(research);
    require(read_private_file(research / identity_file, 1024) == read_private_file(state / identity_file, 1024) &&
                (read_only || !::access(research.c_str(), W_OK)),
            "research_volume_mismatch");
}

void Policy::check_active() const {
    check_storage();
    active(*this);
}

std::string Policy::approval_digest() const {
    check_storage();
    refuse_symlinks(path);
    require(sha256_hex(read_private_file(path, 1 << 20)) == source_hash_, "publication_changed");
    return ai::content_digest_of(active(*this));
}

std::optional<Manifest> Policy::select(const std::string& mode, const std::string& source, const std::string& subject,
                                       const std::string& revision) const {
    bool wrong_revision = false;
    for (const auto& grant : grants) {
        if (grant.mode != mode || grant.source != source || (!grant.subject.empty() && grant.subject != subject))
            continue;
        if (grant.revision != revision) {
            wrong_revision = true;
            continue;
        }
        require(*parse_instant(grant.approval.expires_at) > now_seconds(), "grant_expired");
        auto selected = grant;
        selected.subject = subject;
        selected.installation_sha256 = sha256_hex(installation());
        return selected;
    }
    require(!wrong_revision, "unapproved_revision");
    return std::nullopt;
}

const Destination& Policy::authorize(const Manifest& m) const {
    check_actor(*this, m);
    // Read the actual configuration at each publication boundary. Only an
    // identical file can reuse the parsed routes. Volume and approval proofs
    // still have to match on every access.
    refuse_symlinks(path);
    std::optional<Policy> changed;
    if (sha256_hex(read_private_file(path, 1 << 20)) != source_hash_) {
        changed = load(path);
        check_actor(*changed, m);
    }
    const auto& current = changed ? *changed : *this;
    const auto proof = active(current, &m);
    require(current.state == state && current.out == out && current.research == research &&
                current.originals == originals,
            "producer_volume_mismatch");
    const auto& destination = destinations.at(m.destination);
    if (!destination.directory.empty()) {
        try {
            require(proof.find("volumes")->str(m.destination) == marker(destination.directory),
                    "recipient_volume_mismatch");
        } catch (const DatabaseError&) {
            // A detached recipient is a route outage. A local ledger failure must still stop the worker.
            throw Refusal("recipient_unavailable");
        }
    }
    return destination;
}

void Policy::authorize_archive(const Manifest& m) const {
    require(archive && archive->grants.contains(m.approval.id), "archive_grant_required");
    authorize(m);
    require(sha256_hex(read_private_file(path, 1 << 20)) == source_hash_, "archive_policy_changed");
    const auto approved = active(*this);
    require(approved.find("archive") && *approved.find("archive") == archive->review(), "archive_approval_changed");
}

Locate Policy::local(const Manifest& m) const {
    fs::path directory = out;
    if (m.mode == "mission") {
        require(m.subject.starts_with("mission-") && identifier(m.subject.substr(8)), "invalid_mission");
        directory = state / "missions" / m.subject.substr(8);
    }
    if (m.mode == "research") {
        require(!research.empty() && identifier(m.subject), "invalid_research");
        check_research(true);
        directory = research;
    }
    return [directory, store = originals](const Member& member) {
        require(relative_key(member.name), "invalid_member");
        if (member.role == "metadata") {
            require(digest(member.sha256), "invalid_metadata");
            return directory / ".ghimera-metadata" / (member.sha256 + ".jsonl.gz");
        }
        if (member.role == "original") {
            require(!store.empty() && digest(member.sha256), "missing_original_store");
            return store / member.sha256;
        }
        if (member.role == "items") return directory / stored_batch(directory, member.name);
        return directory / member.name;
    };
}
}  // namespace ghn::publication
